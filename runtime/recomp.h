/* recomp.h - guest CPU state + helpers used by every recompiled function.
 * Guest = AArch64 (Cortex-A57, ARMv8.0, no LSE). Guest address A lives at host g_mem + A. */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>

typedef union V128 {
    uint8_t u8[16]; int8_t s8[16]; uint16_t u16[8]; int16_t s16[8];
    uint32_t u32[4]; int32_t s32[4]; uint64_t u64[2]; int64_t s64[2];
    float f32[4]; double f64[2]; _Float16 f16[8];
} V128;

typedef struct Ctx {
    uint64_t x[32];          /* x[31] = SP ; XZR is never stored */
    V128 v[32];
    uint32_t n, z, cf, vf;   /* NZCV */
    uint64_t tpidr, tpidrro, fpcr, fpsr;
    uint64_t excl_addr, excl_v0, excl_v1; uint32_t excl_size;
    void *user;              /* runtime: owning thread */
} Ctx;

extern uint8_t *g_mem;

/* ---------------------------------------------------------------- runtime entry points */
void rt_call(Ctx *c, uint64_t target);                    /* indirect call / tail call */
/* setjmp call sites (tools/find_setjmp.py): the recompiler emits
 *   c->x[30] = ret; if (!RT_SETJMP(c, ret)) <call setjmp>;
 * which registers a native resume point for (ret, current guest sp). When the guest longjmp later "returns" to ret
 * with that sp, rt_call finds the point and __builtin_longjmp()s back into this very frame, which continues after
 * the call with the registers the guest longjmp restored (x0 = its value). */
/* The CRT setjmp/longjmp are used (not __builtin_setjmp): they save and restore every non-volatile host register,
 * so the resumed frame still has its Ctx pointer and other locals. */
#include <setjmp.h>
jmp_buf *rt_jmp_pad(Ctx *c, uint64_t ret);
#define RT_SETJMP(c, ret) setjmp(*rt_jmp_pad((c), (ret)))
/* C++ exceptions (tools/find_eh.py): a function with landing pads registers one resume point per invocation at
 * its first protected call; the guest unwinder's jump to a landing pad of that function (same sp) longjmps back
 * here and the function dispatches on rt_eh_target() to the landing pad label. */
jmp_buf *rt_eh_frame(Ctx *c, uint64_t func);
uint64_t rt_eh_target(void);
void rt_eh_bad(Ctx *c);
#define RT_EH_FRAME(c, f) setjmp(*rt_eh_frame((c), (f)))
void rt_svc(Ctx *c, uint32_t imm);
void rt_trap(Ctx *c, uint64_t pc, uint32_t word);         /* BRK/UDF/HLT */
void rt_unimpl(Ctx *c, uint64_t pc, const char *text);    /* instruction the translator does not know */
uint64_t rt_sysreg_read(Ctx *c, uint32_t sysreg);
void rt_sysreg_write(Ctx *c, uint32_t sysreg, uint64_t v);
void rt_sys(Ctx *c, uint64_t pc, const char *op, uint64_t arg); /* DC/IC/TLBI */

/* ---------------------------------------------------------------- memory */
#define HM(a) (g_mem + (uint64_t)(a))
static inline uint8_t  RD8 (uint64_t a) { return *HM(a); }
static inline uint16_t RD16(uint64_t a) { uint16_t v; memcpy(&v, HM(a), 2); return v; }
static inline uint32_t RD32(uint64_t a) { uint32_t v; memcpy(&v, HM(a), 4); return v; }
static inline uint64_t RD64(uint64_t a) { uint64_t v; memcpy(&v, HM(a), 8); return v; }
static inline void WR8 (uint64_t a, uint8_t  v) { *HM(a) = v; }
static inline void WR16(uint64_t a, uint16_t v) { memcpy(HM(a), &v, 2); }
static inline void WR32(uint64_t a, uint32_t v) { memcpy(HM(a), &v, 4); }
static inline void WR64(uint64_t a, uint64_t v) { memcpy(HM(a), &v, 8); }
/* SIMD scalar/vector load: writes `size` bytes, zeroes the rest of the register */
static inline void LDV(Ctx *c, int r, uint64_t a, int size) { V128 t = {0}; memcpy(&t, HM(a), size); c->v[r] = t; }
static inline void STV(Ctx *c, int r, uint64_t a, int size) { memcpy(HM(a), &c->v[r], size); }

/* exclusive monitor (LDXR/STXR) implemented as compare-and-swap on the value seen by LDXR */
#define DEF_EXCL(N, T)                                                                     \
    static inline T LDX##N(Ctx *c, uint64_t a) {                                           \
        T v = __atomic_load_n((T *)HM(a), __ATOMIC_ACQUIRE);                               \
        c->excl_addr = a; c->excl_v0 = v; c->excl_size = N; return v; }                    \
    static inline uint32_t STX##N(Ctx *c, uint64_t a, T v) {                               \
        if (c->excl_size != N || c->excl_addr != a) { c->excl_size = 0; return 1; }        \
        T exp = (T)c->excl_v0; c->excl_size = 0;                                           \
        return __atomic_compare_exchange_n((T *)HM(a), &exp, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1; }
DEF_EXCL(1, uint8_t) DEF_EXCL(2, uint16_t) DEF_EXCL(4, uint32_t) DEF_EXCL(8, uint64_t)
static inline void LDXP8(Ctx *c, uint64_t a, uint64_t *lo, uint64_t *hi) {
    unsigned __int128 v = __atomic_load_n((unsigned __int128 *)HM(a), __ATOMIC_ACQUIRE);
    *lo = (uint64_t)v; *hi = (uint64_t)(v >> 64);
    c->excl_addr = a; c->excl_v0 = *lo; c->excl_v1 = *hi; c->excl_size = 16; }
static inline uint32_t STXP8(Ctx *c, uint64_t a, uint64_t lo, uint64_t hi) {
    if (c->excl_size != 16 || c->excl_addr != a) { c->excl_size = 0; return 1; }
    unsigned __int128 exp = ((unsigned __int128)c->excl_v1 << 64) | c->excl_v0;
    unsigned __int128 nv = ((unsigned __int128)hi << 64) | lo; c->excl_size = 0;
    return __atomic_compare_exchange_n((unsigned __int128 *)HM(a), &exp, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 0 : 1; }
static inline void LDXP4(Ctx *c, uint64_t a, uint32_t *lo, uint32_t *hi) {
    uint64_t v = LDX8(c, a); c->excl_size = 8; *lo = (uint32_t)v; *hi = (uint32_t)(v >> 32); }
static inline uint32_t STXP4(Ctx *c, uint64_t a, uint32_t lo, uint32_t hi) {
    return STX8(c, a, ((uint64_t)hi << 32) | lo); }

/* ---------------------------------------------------------------- flags */
static inline uint64_t ADDF64(Ctx *c, uint64_t a, uint64_t b, uint64_t ci) {
    unsigned __int128 s = (unsigned __int128)a + b + ci; uint64_t r = (uint64_t)s;
    c->n = r >> 63; c->z = r == 0; c->cf = (uint32_t)(s >> 64); c->vf = (((a ^ r) & (b ^ r)) >> 63) & 1; return r; }
static inline uint32_t ADDF32(Ctx *c, uint32_t a, uint32_t b, uint32_t ci) {
    uint64_t s = (uint64_t)a + b + ci; uint32_t r = (uint32_t)s;
    c->n = r >> 31; c->z = r == 0; c->cf = (uint32_t)(s >> 32); c->vf = (((a ^ r) & (b ^ r)) >> 31) & 1; return r; }
static inline uint64_t LOGF64(Ctx *c, uint64_t r) { c->n = r >> 63; c->z = r == 0; c->cf = 0; c->vf = 0; return r; }
static inline uint32_t LOGF32(Ctx *c, uint32_t r) { c->n = r >> 31; c->z = r == 0; c->cf = 0; c->vf = 0; return r; }
static inline void SETNZCV(Ctx *c, uint32_t f) { c->n = f >> 3 & 1; c->z = f >> 2 & 1; c->cf = f >> 1 & 1; c->vf = f & 1; }
static inline uint64_t GETNZCV(Ctx *c) { return ((uint64_t)c->n << 31) | ((uint64_t)c->z << 30) | ((uint64_t)c->cf << 29) | ((uint64_t)c->vf << 28); }
static inline void PUTNZCV(Ctx *c, uint64_t v) { SETNZCV(c, (uint32_t)(v >> 28) & 15); }
#define C_EQ (c->z)
#define C_NE (!c->z)
#define C_HS (c->cf)
#define C_LO (!c->cf)
#define C_MI (c->n)
#define C_PL (!c->n)
#define C_VS (c->vf)
#define C_VC (!c->vf)
#define C_HI (c->cf && !c->z)
#define C_LS (!(c->cf && !c->z))
#define C_GE (c->n == c->vf)
#define C_LT (c->n != c->vf)
#define C_GT (!c->z && c->n == c->vf)
#define C_LE (!(!c->z && c->n == c->vf))
#define C_AL 1

/* ---------------------------------------------------------------- integer helpers */
static inline uint64_t ROR64(uint64_t x, unsigned n) { n &= 63; return n ? (x >> n) | (x << (64 - n)) : x; }
static inline uint32_t ROR32(uint32_t x, unsigned n) { n &= 31; return n ? (x >> n) | (x << (32 - n)) : x; }
static inline uint64_t UDIV64(uint64_t a, uint64_t b) { return b ? a / b : 0; }
static inline uint32_t UDIV32(uint32_t a, uint32_t b) { return b ? a / b : 0; }
static inline int64_t SDIV64(int64_t a, int64_t b) { return b == 0 ? 0 : (b == -1 ? (int64_t)(0 - (uint64_t)a) : a / b); }
static inline int32_t SDIV32(int32_t a, int32_t b) { return b == 0 ? 0 : (b == -1 ? (int32_t)(0 - (uint32_t)a) : a / b); }
static inline uint64_t CLZ64(uint64_t x) { return x ? __builtin_clzll(x) : 64; }
static inline uint32_t CLZ32(uint32_t x) { return x ? __builtin_clz(x) : 32; }
static inline uint64_t CLS64(uint64_t x) { return CLZ64((x ^ (x << 1)) | 1) ; }
static inline uint32_t CLS32(uint32_t x) { return CLZ32((x ^ (x << 1)) | 1); }
static inline uint64_t RBIT64(uint64_t x) { return __builtin_bitreverse64(x); }
static inline uint32_t RBIT32(uint32_t x) { return __builtin_bitreverse32(x); }
static inline uint64_t REV16_64(uint64_t x) { return ((x & 0x00FF00FF00FF00FFull) << 8) | ((x >> 8) & 0x00FF00FF00FF00FFull); }
static inline uint32_t REV16_32(uint32_t x) { return ((x & 0x00FF00FFu) << 8) | ((x >> 8) & 0x00FF00FFu); }
static inline uint64_t REV32_64(uint64_t x) { return ((uint64_t)__builtin_bswap32((uint32_t)x)) | ((uint64_t)__builtin_bswap32((uint32_t)(x >> 32)) << 32); }
static inline uint64_t MULH_S(int64_t a, int64_t b) { return (uint64_t)(((__int128)a * b) >> 64); }
static inline uint64_t MULH_U(uint64_t a, uint64_t b) { return (uint64_t)(((unsigned __int128)a * b) >> 64); }

/* ---------------------------------------------------------------- FP helpers (ARM semantics) */
static inline float  FMAXS(float a, float b)   { if (a != a || b != b) return a + b; if (a == 0 && b == 0) return signbit(a) ? b : a; return a > b ? a : b; }
static inline float  FMINS(float a, float b)   { if (a != a || b != b) return a + b; if (a == 0 && b == 0) return signbit(a) ? a : b; return a < b ? a : b; }
static inline double FMAXD(double a, double b) { if (a != a || b != b) return a + b; if (a == 0 && b == 0) return signbit(a) ? b : a; return a > b ? a : b; }
static inline double FMIND(double a, double b) { if (a != a || b != b) return a + b; if (a == 0 && b == 0) return signbit(a) ? a : b; return a < b ? a : b; }
static inline float  FMAXNMS(float a, float b)   { if (a != a) return b; if (b != b) return a; return FMAXS(a, b); }
static inline float  FMINNMS(float a, float b)   { if (a != a) return b; if (b != b) return a; return FMINS(a, b); }
static inline double FMAXNMD(double a, double b) { if (a != a) return b; if (b != b) return a; return FMAXD(a, b); }
static inline double FMINNMD(double a, double b) { if (a != a) return b; if (b != b) return a; return FMIND(a, b); }
static inline void FCMP(Ctx *c, double a, double b) {
    if (a != a || b != b) SETNZCV(c, 3); else if (a == b) SETNZCV(c, 6); else if (a < b) SETNZCV(c, 8); else SETNZCV(c, 2); }
static inline double RNDA(double x) { return round(x); }           /* ties away */
static inline double RNDN(double x) { return nearbyint(x); }       /* ties even (default rounding mode) */
/* float -> int with ARM saturation (NaN -> 0) */
#define DEF_CVT(NAME, IT, LO, HI)                                                         \
    static inline IT NAME(double x) { if (x != x) return 0; if (x <= (double)(LO)) return LO; \
        if (x >= (double)(HI)) return HI; return (IT)x; }
DEF_CVT(CVT_S32, int32_t, INT32_MIN, INT32_MAX)
DEF_CVT(CVT_U32, uint32_t, 0, UINT32_MAX)
static inline int64_t CVT_S64(double x) { if (x != x) return 0; if (x <= -9223372036854775808.0) return INT64_MIN; if (x >= 9223372036854775808.0) return INT64_MAX; return (int64_t)x; }
static inline uint64_t CVT_U64(double x) { if (x != x || x <= 0) return 0; if (x >= 18446744073709551616.0) return UINT64_MAX; return (uint64_t)x; }
static inline int16_t CVT_S16(double x) { if (x != x) return 0; if (x <= -32768.0) return INT16_MIN; if (x >= 32767.0) return INT16_MAX; return (int16_t)x; }
static inline uint16_t CVT_U16(double x) { if (x != x || x <= 0) return 0; if (x >= 65535.0) return UINT16_MAX; return (uint16_t)x; }
/* long double is 80-bit on mingw: exact for uint64 -> float/double rounding through it is not, so use the compiler casts directly */

static inline unsigned CLSN(int64_t a, int e) { uint64_t x = (uint64_t)a << (64 - e); unsigned n = (unsigned)CLS64(x); return n < (unsigned)(e - 1) ? n : (unsigned)(e - 1); }

/* FRECPE / FRSQRTE: ARM reciprocal estimates (8-bit precision tables, ARM ARM pseudocode) */
static inline uint32_t recip_est_u(uint32_t a) { /* a in [256,511] -> [256,511] */
    a = a * 2 + 1; uint32_t b = (1u << 19) / a; return (b + 1) / 2; }
static inline uint32_t rsqrt_est_u(uint32_t a) { /* a in [128,511] */
    if (a < 256) a = a * 2 + 1; else { a = (a >> 1) << 1; a = (a + 1) * 2; }
    uint32_t b = 512; while (a * (b + 1) * (b + 1) < (1u << 28)) b++; return (b + 1) / 2; }
static inline float FRECPES(float x) {
    uint32_t u; memcpy(&u, &x, 4); uint32_t sign = u & 0x80000000u; int exp = (u >> 23) & 0xFF; uint32_t frac = u & 0x7FFFFF;
    if (x != x) return x + x;
    if (exp == 0 && frac < 0x200000u) { u = sign | 0x7F800000u; memcpy(&x, &u, 4); return x; } /* |x| < 2^-128 -> inf */
    if (exp == 0xFF) { u = sign; memcpy(&x, &u, 4); return x; }
    uint64_t f = (uint64_t)frac << 29; /* 52-bit fraction */
    if (exp == 0) { if (!(f & (1ull << 51))) { exp = -1; f = (f << 2) & ((1ull << 52) - 1); } else { f = (f << 1) & ((1ull << 52) - 1); } }
    uint32_t sc = (uint32_t)(256 + (f >> 44)); uint32_t est = recip_est_u(sc);
    int rexp = 253 - exp; uint32_t rfrac = (est & 0xFF) << 15;
    if (rexp == 0) { rfrac = (1u << 22) | (rfrac >> 1); } else if (rexp == -1) { rfrac = (1u << 21) | (rfrac >> 2); rexp = 0; }
    u = sign | ((uint32_t)rexp << 23) | rfrac; memcpy(&x, &u, 4); return x; }
static inline float FRSQRTES(float x) {
    uint32_t u; memcpy(&u, &x, 4); int exp = (u >> 23) & 0xFF; uint32_t frac = u & 0x7FFFFF;
    if (x != x) return x + x;
    if (exp == 0 && frac == 0) { u = (u & 0x80000000u) | 0x7F800000u; memcpy(&x, &u, 4); return x; }
    if (u & 0x80000000u) { u = 0x7FC00000u; memcpy(&x, &u, 4); return x; }
    if (exp == 0xFF) return 0.0f;
    uint64_t f = (uint64_t)frac << 29;
    if (exp == 0) { while (!(f & (1ull << 51))) { f <<= 1; exp--; } f = (f << 1) & ((1ull << 52) - 1); }
    uint32_t sc = (exp & 1) == 0 ? (uint32_t)(256 + (f >> 44)) : (uint32_t)(128 + (f >> 45));
    uint32_t est = rsqrt_est_u(sc); int rexp = (380 - exp) / 2;
    u = ((uint32_t)rexp << 23) | ((est & 0xFF) << 15); memcpy(&x, &u, 4); return x; }
static inline double FRECPED(double x) { return 1.0 / x; }   /* TODO exact table (double variant is rare) */
static inline double FRSQRTED(double x) { return 1.0 / sqrt(x); }

/* ---------------------------------------------------------------- saturating / shift helpers for SIMD */
static inline int64_t SATS(__int128 v, int bits) { __int128 hi = ((__int128)1 << (bits - 1)) - 1, lo = -hi - 1; return (int64_t)(v > hi ? hi : v < lo ? lo : v); }
static inline uint64_t SATU(__int128 v, int bits) { __int128 hi = bits == 64 ? (__int128)UINT64_MAX : (((__int128)1 << bits) - 1); return (uint64_t)(v > hi ? hi : v < 0 ? 0 : v); }
/* register-controlled shift (SSHL/USHL/SRSHL/URSHL/SQSHL/UQSHL/SQRSHL/UQRSHL): amount = signed low byte */
static inline __int128 VSHL(__int128 v, int8_t sh, int round) {
    if (sh >= 0) { if (sh >= 64 && v) return v < 0 ? -((__int128)1 << 120) : ((__int128)1 << 120); return v << sh; }
    int r = -sh; if (r >= 127) return round ? 0 : (v < 0 ? -1 : 0);
    __int128 rv = round ? ((__int128)1 << (r - 1)) : 0; return (v + rv) >> r; }
/* FRECPS / FRSQRTS: fused, single rounding; inf*0 special cases */
static inline float FRECPSS(float a, float b) { if ((isinf(a) && b == 0) || (a == 0 && isinf(b))) return 2.0f; return fmaf(-a, b, 2.0f); }
static inline double FRECPSD(double a, double b) { if ((isinf(a) && b == 0) || (a == 0 && isinf(b))) return 2.0; return fma(-a, b, 2.0); }
static inline float FRSQRTSS(float a, float b) { if ((isinf(a) && b == 0) || (a == 0 && isinf(b))) return 1.5f; return (float)(fma(-(double)a, (double)b, 3.0) * 0.5); }
static inline double FRSQRTSD(double a, double b) { if ((isinf(a) && b == 0) || (a == 0 && isinf(b))) return 1.5; return (double)(fmal(-(long double)a, (long double)b, 3.0L) * 0.5L); }

/* ---------------------------------------------------------------- CRC32 / crypto extension (ARM ARM pseudocode) */
static inline uint32_t CRC_GEN(uint32_t crc, uint64_t data, int bits, uint32_t poly) {
    crc ^= (uint32_t)data; uint64_t d = data >> 32;            /* bits beyond 32 fed in afterwards */
    if (bits <= 32) { if (bits < 32) crc ^= 0; }
    for (int i = 0; i < (bits < 32 ? bits : 32); i++) crc = (crc >> 1) ^ (poly & (0u - (crc & 1)));
    if (bits == 64) { crc ^= (uint32_t)d; for (int i = 0; i < 32; i++) crc = (crc >> 1) ^ (poly & (0u - (crc & 1))); }
    return crc; }
static inline uint32_t CRC32_ISO(uint32_t acc, uint64_t data, int bits) {
    if (bits < 32) data &= (1ull << bits) - 1; return CRC_GEN(acc, data, bits, 0xEDB88320u); }
static inline uint32_t CRC32_C(uint32_t acc, uint64_t data, int bits) {
    if (bits < 32) data &= (1ull << bits) - 1; return CRC_GEN(acc, data, bits, 0x82F63B78u); }

static inline uint8_t GMUL(uint8_t a, uint8_t b) { uint8_t p = 0; while (b) { if (b & 1) p ^= a; a = (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1B : 0)); b >>= 1; } return p; }
static inline uint8_t AES_SBOX(uint8_t x, int inv) {
    static uint8_t fwd[256], rev[256]; static int ready;
    if (!ready) {
        for (int i = 0; i < 256; i++) {
            uint8_t inv_ = 0; if (i) for (int j = 1; j < 256; j++) if (GMUL((uint8_t)i, (uint8_t)j) == 1) { inv_ = (uint8_t)j; break; }
            uint8_t s = inv_; uint8_t r = s;
            for (int k = 1; k <= 4; k++) r ^= (uint8_t)((s << k) | (s >> (8 - k)));
            r ^= 0x63; fwd[i] = r; rev[r] = (uint8_t)i; }
        __atomic_store_n(&ready, 1, __ATOMIC_RELEASE); }
    return inv ? rev[x] : fwd[x]; }
static inline void AESE(V128 *d, const V128 *n) { V128 s, o; for (int i = 0; i < 16; i++) s.u8[i] = d->u8[i] ^ n->u8[i];
    for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) o.u8[r + 4 * c] = AES_SBOX(s.u8[r + 4 * ((c + r) & 3)], 0); *d = o; }
static inline void AESD(V128 *d, const V128 *n) { V128 s, o; for (int i = 0; i < 16; i++) s.u8[i] = d->u8[i] ^ n->u8[i];
    for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) o.u8[r + 4 * c] = AES_SBOX(s.u8[r + 4 * ((c - r) & 3)], 1); *d = o; }
static inline void AESMC(V128 *d) { V128 o; for (int c = 0; c < 4; c++) { uint8_t *a = &d->u8[4 * c];
    o.u8[4*c+0] = GMUL(a[0],2) ^ GMUL(a[1],3) ^ a[2] ^ a[3]; o.u8[4*c+1] = a[0] ^ GMUL(a[1],2) ^ GMUL(a[2],3) ^ a[3];
    o.u8[4*c+2] = a[0] ^ a[1] ^ GMUL(a[2],2) ^ GMUL(a[3],3); o.u8[4*c+3] = GMUL(a[0],3) ^ a[1] ^ a[2] ^ GMUL(a[3],2); } *d = o; }
static inline void AESIMC(V128 *d) { V128 o; for (int c = 0; c < 4; c++) { uint8_t *a = &d->u8[4 * c];
    o.u8[4*c+0] = GMUL(a[0],14) ^ GMUL(a[1],11) ^ GMUL(a[2],13) ^ GMUL(a[3],9);
    o.u8[4*c+1] = GMUL(a[0],9) ^ GMUL(a[1],14) ^ GMUL(a[2],11) ^ GMUL(a[3],13);
    o.u8[4*c+2] = GMUL(a[0],13) ^ GMUL(a[1],9) ^ GMUL(a[2],14) ^ GMUL(a[3],11);
    o.u8[4*c+3] = GMUL(a[0],11) ^ GMUL(a[1],13) ^ GMUL(a[2],9) ^ GMUL(a[3],14); } *d = o; }

static inline uint32_t ROL32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
static inline void SHA1_ROUNDS(V128 *d, const V128 *n, const V128 *m, int kind) {
    uint32_t x[4] = {d->u32[0], d->u32[1], d->u32[2], d->u32[3]}, y = n->u32[0];
    for (int e = 0; e < 4; e++) {
        uint32_t b = x[1], c_ = x[2], dd = x[3], t;
        t = kind == 0 ? ((b & c_) | (~b & dd)) : kind == 1 ? (b ^ c_ ^ dd) : ((b & c_) | (b & dd) | (c_ & dd));
        y = y + ROL32(x[0], 5) + t + m->u32[e];
        x[1] = ROL32(x[1], 30);
        uint32_t ny = x[3]; x[3] = x[2]; x[2] = x[1]; x[1] = x[0]; x[0] = y; y = ny; }
    for (int i = 0; i < 4; i++) d->u32[i] = x[i]; }
static inline void SHA1C(V128 *d, const V128 *n, const V128 *m) { SHA1_ROUNDS(d, n, m, 0); }
static inline void SHA1P(V128 *d, const V128 *n, const V128 *m) { SHA1_ROUNDS(d, n, m, 1); }
static inline void SHA1M(V128 *d, const V128 *n, const V128 *m) { SHA1_ROUNDS(d, n, m, 2); }
static inline void SHA1SU0(V128 *d, const V128 *n, const V128 *m) { V128 r;
    r.u32[0] = d->u32[2]; r.u32[1] = d->u32[3]; r.u32[2] = n->u32[0]; r.u32[3] = n->u32[1];
    for (int i = 0; i < 4; i++) r.u32[i] ^= d->u32[i] ^ m->u32[i]; *d = r; }
static inline void SHA1SU1(V128 *d, const V128 *n) { uint32_t t[4] = {d->u32[0] ^ n->u32[1], d->u32[1] ^ n->u32[2], d->u32[2] ^ n->u32[3], d->u32[3]};
    d->u32[0] = ROL32(t[0], 1); d->u32[1] = ROL32(t[1], 1); d->u32[2] = ROL32(t[2], 1); d->u32[3] = ROL32(t[3], 1) ^ ROL32(t[0], 2); }
static inline void SHA256_HASH(uint32_t x[4], uint32_t y[4], const V128 *w) {
    for (int e = 0; e < 4; e++) {
        uint32_t chs = (y[0] & y[1]) | (~y[0] & y[2]);
        uint32_t maj = (x[0] & x[1]) | (x[0] & x[2]) | (x[1] & x[2]);
        uint32_t s1 = ROR32(y[0], 6) ^ ROR32(y[0], 11) ^ ROR32(y[0], 25);
        uint32_t s0 = ROR32(x[0], 2) ^ ROR32(x[0], 13) ^ ROR32(x[0], 22);
        uint32_t t = y[3] + s1 + chs + w->u32[e];
        x[3] = t + x[3];
        y[3] = t + s0 + maj;
        uint32_t x3 = x[3], y3 = y[3];
        x[3] = x[2]; x[2] = x[1]; x[1] = x[0]; x[0] = y3;
        y[3] = y[2]; y[2] = y[1]; y[1] = y[0]; y[0] = x3; } }
static inline void SHA256H(V128 *d, const V128 *n, const V128 *m) { uint32_t x[4], y[4];
    for (int i = 0; i < 4; i++) { x[i] = d->u32[i]; y[i] = n->u32[i]; } SHA256_HASH(x, y, m); for (int i = 0; i < 4; i++) d->u32[i] = x[i]; }
static inline void SHA256H2(V128 *d, const V128 *n, const V128 *m) { uint32_t x[4], y[4];
    for (int i = 0; i < 4; i++) { x[i] = n->u32[i]; y[i] = d->u32[i]; } SHA256_HASH(x, y, m); for (int i = 0; i < 4; i++) d->u32[i] = y[i]; }
static inline void SHA256SU0(V128 *d, const V128 *n) { uint32_t t[4] = {d->u32[1], d->u32[2], d->u32[3], n->u32[0]};
    for (int e = 0; e < 4; e++) { uint32_t x = t[e]; x = ROR32(x, 7) ^ ROR32(x, 18) ^ (x >> 3); d->u32[e] += x; } }
static inline void SHA256SU1(V128 *d, const V128 *n, const V128 *m) {
    uint32_t t0[4] = {n->u32[1], n->u32[2], n->u32[3], m->u32[0]}, r[4];
    for (int e = 0; e < 2; e++) { uint32_t x = m->u32[2 + e]; x = ROR32(x, 17) ^ ROR32(x, 19) ^ (x >> 10); r[e] = x + d->u32[e] + t0[e]; }
    for (int e = 2; e < 4; e++) { uint32_t x = r[e - 2]; x = ROR32(x, 17) ^ ROR32(x, 19) ^ (x >> 10); r[e] = x + d->u32[e] + t0[e]; }
    for (int i = 0; i < 4; i++) d->u32[i] = r[i]; }
static inline uint16_t PMUL8(uint8_t a, uint8_t b) { uint16_t r = 0; for (int i = 0; i < 8; i++) if (b >> i & 1) r ^= (uint16_t)a << i; return r; }
static inline void PMULL64(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi) { uint64_t l = 0, h = 0;
    for (int i = 0; i < 64; i++) if (b >> i & 1) { l ^= a << i; if (i) h ^= a >> (64 - i); } *lo = l; *hi = h; }
