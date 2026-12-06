/* kernel.c - Horizon kernel replacement: memory, handles, threads, synchronisation, SVC dispatch, boot. */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"

uint8_t *g_mem;
int g_log_svc = 1, g_log_ipc = 1;
extern uint64_t g_hid_shmem_guest_dbg;
static SRWLOCK g_klock = SRWLOCK_INIT;      /* protects arbitration lists + memory map */
static CRITICAL_SECTION g_logcs;
static FILE *g_logf;

void nvn_dump_stats(void);
void gpu_dump_stats(void);
void klog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    EnterCriticalSection(&g_logcs);
    KThread *t = cur_thread();
    fprintf(g_logf, "[%5llu] ", t ? (unsigned long long)t->id : 0ULL);
    vfprintf(g_logf, fmt, ap); fputc('\n', g_logf); fflush(g_logf);
    LeaveCriticalSection(&g_logcs);
    va_end(ap);
}
void kpanic(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    EnterCriticalSection(&g_logcs);
    fprintf(g_logf, "PANIC: "); vfprintf(g_logf, fmt, ap); fputc('\n', g_logf); fflush(g_logf);
    fprintf(stderr, "PANIC: "); va_end(ap); va_start(ap, fmt); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    char msg[1024]; va_end(ap); va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap);
    LeaveCriticalSection(&g_logcs);
    va_end(ap);
    static int dumping; if (!dumping) { dumping = 1; nvn_dump_stats(); gpu_dump_stats(); }
    char box[1300]; snprintf(box, sizeof box, "%s\n\n(details in ssbu.log next to ssbu.exe)", msg);
    if (!getenv("SSBU_NOBOX")) MessageBoxA(NULL, box, "SSBU recomp - stopped", MB_OK | MB_ICONERROR);
    ExitProcess(1);
}

/* ================================================================ dispatch table (all modules) */
extern const RtFunc rt_table_main[], rt_table_sdk[], rt_table_subsdk0[], rt_table_rtld[];
extern const unsigned rt_table_main_count, rt_table_sdk_count, rt_table_subsdk0_count, rt_table_rtld_count;
static RtFunc *g_funcs; static unsigned g_nfuncs;
static int cmp_func(const void *a, const void *b) {
    uint64_t x = ((const RtFunc *)a)->addr, y = ((const RtFunc *)b)->addr; return x < y ? -1 : x > y; }
extern const RtFunc *const rt_extra_tables[];      /* NRO modules (work/recomp/extra_tables.c) */
extern const unsigned *const rt_extra_counts[];
#define MAX_TABLES (4 + 256)   /* rtld, main, subsdk0, sdk + one per NRO slot (ro.c MAX_NRO) */
static void table_init(void) {
    static const RtFunc *t[MAX_TABLES] = {rt_table_rtld, rt_table_main, rt_table_subsdk0, rt_table_sdk};
    static unsigned n[MAX_TABLES] = {0};
    n[0] = rt_table_rtld_count; n[1] = rt_table_main_count; n[2] = rt_table_subsdk0_count; n[3] = rt_table_sdk_count;
    int nt = 4;
    for (int i = 0; rt_extra_tables[i]; i++, nt++) {
        if (nt == MAX_TABLES) kpanic("more than %d recompiled modules", MAX_TABLES);
        t[nt] = rt_extra_tables[i]; n[nt] = *rt_extra_counts[i];
    }
    g_nfuncs = 0;
    for (int i = 0; i < nt; i++) g_nfuncs += n[i];
    g_funcs = malloc(sizeof(RtFunc) * g_nfuncs);
    unsigned k = 0;
    for (int i = 0; i < nt; i++) { memcpy(g_funcs + k, t[i], sizeof(RtFunc) * n[i]); k += n[i]; }
    qsort(g_funcs, g_nfuncs, sizeof(RtFunc), cmp_func);
}
static const RtFunc *func_floor(uint64_t a) {
    unsigned lo = 0, hi = g_nfuncs;
    while (lo < hi) { unsigned m = (lo + hi) / 2; if (g_funcs[m].addr <= a) lo = m + 1; else hi = m; }
    return lo ? &g_funcs[lo - 1] : NULL;
}
int thunk_is(uint64_t a);
void thunk_call(Ctx *c, uint64_t target);
void nvn_dump_stats(void);
void gpu_dump_stats(void);
void nvn_init(void);
void rt_override(uint64_t addr, void (*fn)(Ctx *), void (**orig)(Ctx *)) {
    const RtFunc *f = func_floor(addr);
    if (!f || f->addr != addr) kpanic("rt_override: no function at %#llx", (unsigned long long)addr);
    if (orig) *orig = f->fn;
    ((RtFunc *)f)->fn = fn;
}
int rt_has_function(uint64_t addr) { const RtFunc *f = func_floor(addr); return f && f->addr == addr; }
/* ---- setjmp / longjmp resume points (see RT_SETJMP in recomp.h), one stack of points per guest context */
typedef struct JmpPad { uint64_t ret, sp, func; int kind; jmp_buf jb; } JmpPad;   /* kind 0 setjmp, 1 EH frame */
#define MAX_PADS 256
typedef struct PadStack { Ctx *ctx; int n; JmpPad pad[MAX_PADS]; } PadStack;
#define PAD_MAP 4096
static PadStack *g_padmap[PAD_MAP];
static SRWLOCK g_padlock = SRWLOCK_INIT;
static PadStack *pads_for(Ctx *c, int create) {
    unsigned h = (unsigned)(((uintptr_t)c >> 4) * 2654435761u) % PAD_MAP;
    AcquireSRWLockShared(&g_padlock);
    for (unsigned i = 0; i < PAD_MAP; i++) {
        PadStack *p = g_padmap[(h + i) % PAD_MAP];
        if (!p) break;
        if (p->ctx == c) { ReleaseSRWLockShared(&g_padlock); return p; }
    }
    ReleaseSRWLockShared(&g_padlock);
    if (!create) return NULL;
    AcquireSRWLockExclusive(&g_padlock);
    for (unsigned i = 0; i < PAD_MAP; i++) {
        PadStack **slot = &g_padmap[(h + i) % PAD_MAP];
        if (*slot && (*slot)->ctx == c) { PadStack *p = *slot; ReleaseSRWLockExclusive(&g_padlock); return p; }
        if (!*slot) {
            *slot = calloc(1, sizeof **slot); (*slot)->ctx = c;
            PadStack *p = *slot; ReleaseSRWLockExclusive(&g_padlock); return p;
        }
    }
    kpanic("setjmp: too many guest contexts");
}
static const RtFunc *func_floor(uint64_t a);
static JmpPad *pad_push(Ctx *c, int kind, uint64_t ret, uint64_t func) {
    PadStack *ps = pads_for(c, 1);
    uint64_t sp = c->x[31];
    /* frames deeper than this one have returned; at the same sp, points of another function belong to a frame that
     * has returned too; this site's previous point is replaced */
    int k = 0;
    for (int i = 0; i < ps->n; i++) {
        JmpPad *p = &ps->pad[i];
        if (p->sp < sp || (p->sp == sp && (p->func != func || (p->kind == kind && p->ret == ret)))) continue;
        if (k != i) ps->pad[k] = *p;
        k++;
    }
    ps->n = k;
    if (ps->n == MAX_PADS) {   /* drop the outermost point (oldest) */
        memmove(&ps->pad[0], &ps->pad[1], sizeof(JmpPad) * (MAX_PADS - 1)); ps->n--;
        static int warned; if (!warned++) klog("setjmp: more than %d live resume points, dropping the oldest", MAX_PADS);
    }
    JmpPad *p = &ps->pad[ps->n++];
    p->ret = ret; p->sp = sp; p->func = func; p->kind = kind;
    return p;
}
jmp_buf *rt_jmp_pad(Ctx *c, uint64_t ret) {
    const RtFunc *f = func_floor(ret);
    return &pad_push(c, 0, ret, f ? f->addr : 0)->jb;
}
jmp_buf *rt_eh_frame(Ctx *c, uint64_t func) { return &pad_push(c, 1, 0, func)->jb; }
static __thread uint64_t t_eh_target;
uint64_t rt_eh_target(void) { return t_eh_target; }
void rt_eh_bad(Ctx *c) { kpanic("C++ exception: landing pad %#llx is not a known pad of its function", (unsigned long long)t_eh_target); }
static void rt_jmp_land(Ctx *c, uint64_t target) {
    PadStack *ps = pads_for(c, 0);
    if (!ps) return;
    for (int i = ps->n - 1; i >= 0; i--) {
        JmpPad *p = &ps->pad[i];
        if (p->kind == 0 && p->ret == target && p->sp == c->x[31]) {
            ps->n = i + 1;              /* points of the frames being unwound are gone */
            longjmp(p->jb, 1);
        }
    }
    /* a landing pad: the frame at this sp. Only one function is live at a given sp (pad_push drops the points of
     * other functions at the same sp), and the pad lies after its function's start. func_floor(target) is not
     * usable: the analysis may also have made the landing pad a function of its own. */
    for (int i = ps->n - 1; i >= 0; i--) {
        JmpPad *p = &ps->pad[i];
        if (p->kind == 1 && p->sp == c->x[31] && p->func <= target && target - p->func < 0x100000) {
            ps->n = i + 1;
            t_eh_target = target;
            longjmp(p->jb, 1);
        }
    }
}
/* std::__terminate(handler) (sdk): an exception was not handled - log who decided so before running the handler */
static void guest_backtrace(Ctx *c);
static void hook_terminate(Ctx *c) {
    klog("eh: std::terminate (handler %#llx) called from %#llx", (unsigned long long)c->x[0], (unsigned long long)c->x[30]);
    guest_backtrace(c);
    kpanic("C++ exception not handled: std::terminate");
}
/* Replace a recompiled function for EVERY caller: rt_override only changes the dispatch table (indirect calls),
 * recompiled code calls most functions directly. Writes `movabs rax, fn; jmp rax` over the start of the host
 * function (the original body is gone, so only for functions that are fully reimplemented). */
static void rt_detour(uint64_t addr, void (*fn)(Ctx *)) {
    const RtFunc *f = func_floor(addr);
    if (!f || f->addr != addr) kpanic("rt_detour: no function at %#llx", (unsigned long long)addr);
    uint8_t *code = (uint8_t *)f->fn;
    DWORD old;
    if (!VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old)) kpanic("rt_detour: VirtualProtect failed");
    code[0] = 0x48; code[1] = 0xB8; memcpy(code + 2, &fn, 8); code[10] = 0xFF; code[11] = 0xE0;
    VirtualProtect(code, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 16);
    ((RtFunc *)f)->fn = fn;
}
/* libunwind's Registers_arm64::jumpto (sdk): restores every register, x30 = landing pad, then `ret`, which the
 * recompiler turns into a plain return. Resume at the landing pad through its frame's resume point instead. */
static void hook_jumpto(Ctx *c) {
    /* Registers_arm64 layout: x0..x29 at 8*i, sp at 0xF8, pc at 0x100, d0..d31 at 0x110 + 8*i */
    uint64_t r = c->x[0];
    for (int i = 2; i < 30; i++) c->x[i] = RD64(r + 8 * i);
    c->x[30] = RD64(r + 0x100);
    c->x[31] = RD64(r + 0xF8);
    for (int i = 0; i < 32; i++) LDV(c, i, r + 0x110 + 8 * i, 8);
    c->x[1] = RD64(r + 8);
    c->x[0] = RD64(r);
    {   /* diagnostics: the first landings */
        static volatile LONG n; if (InterlockedIncrement(&n) <= 64)
            klog("eh: landing pad %#llx sp %#llx (x0 %#llx x1 %#llx)", (unsigned long long)c->x[30], (unsigned long long)c->x[31],
                 (unsigned long long)c->x[0], (unsigned long long)c->x[1]);
    }
    rt_jmp_land(c, c->x[30]);
    kpanic("C++ exception: no resume point for landing pad %#llx (sp %#llx)", (unsigned long long)c->x[30],
           (unsigned long long)c->x[31]);
}

void rt_call(Ctx *c, uint64_t target) {
    if (thunk_is(target)) { thunk_call(c, target); return; }
    const RtFunc *f = func_floor(target);
    if (!f || f->addr != target) {
        rt_jmp_land(c, target);          /* a longjmp back to a setjmp call site does not return */
        kpanic("rt_call: no recompiled function at %#llx (nearest below: %#llx, +%#llx); lr=%#llx",
               (unsigned long long)target, f ? (unsigned long long)f->addr : 0ULL,
               f ? (unsigned long long)(target - f->addr) : 0ULL, (unsigned long long)c->x[30]);
    }
    f->fn(c);
}
void rt_trap(Ctx *c, uint64_t pc, uint32_t w) {
    kpanic("guest trap at %#llx (insn %08x) lr=%#llx x0=%#llx x1=%#llx", (unsigned long long)pc, w,
           (unsigned long long)c->x[30], (unsigned long long)c->x[0], (unsigned long long)c->x[1]);
}
void rt_unimpl(Ctx *c, uint64_t pc, const char *t) { kpanic("untranslated instruction '%s' at %#llx", t, (unsigned long long)pc); }
void rt_sys(Ctx *c, uint64_t pc, const char *op, uint64_t a) {}

uint64_t ticks_now(void) {
    static LARGE_INTEGER f, t0; static int init;
    if (!init) { QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0); init = 1; }
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    uint64_t d = (uint64_t)(t.QuadPart - t0.QuadPart);
    return (uint64_t)((unsigned __int128)d * 19200000ULL / (uint64_t)f.QuadPart);
}
uint64_t rt_sysreg_read(Ctx *c, uint32_t s) {
    switch (s) {
    case 0xDF01: case 0xDF02: return ticks_now();      /* CNTPCT_EL0 / CNTVCT_EL0 */
    case 0xDF00: return 19200000;                       /* CNTFRQ_EL0 */
    case 0xD807: return 4;                              /* DCZID_EL0: 64-byte DC ZVA */
    case 0xD801: return 0x8444C004;                     /* CTR_EL0 (Cortex-A57) */
    case 0xC000: return 0x411FD071;                     /* MIDR_EL1 */
    }
    klog("mrs unknown sysreg %#x -> 0", s); return 0;
}
void rt_sysreg_write(Ctx *c, uint32_t s, uint64_t v) { klog("msr unknown sysreg %#x = %#llx (ignored)", s, (unsigned long long)v); }

/* ================================================================ handles */
#define MAX_HANDLES 8192
static KObject g_obj[MAX_HANDLES];
static SRWLOCK g_hlock = SRWLOCK_INIT;
#define H_CUR_THREAD  0xFFFF8000u
#define H_CUR_PROCESS 0xFFFF8001u
static __thread KThread *t_self;
KThread *cur_thread(void) { return t_self; }

uint32_t handle_new(ObjType t, void *p) {
    AcquireSRWLockExclusive(&g_hlock);
    for (uint32_t i = 1; i < MAX_HANDLES; i++)
        if (g_obj[i].type == OBJ_NONE) { g_obj[i].type = t; g_obj[i].p = p; g_obj[i].refs = 1; ReleaseSRWLockExclusive(&g_hlock);
            return (i << 15) | 1u; }
    ReleaseSRWLockExclusive(&g_hlock);
    kpanic("out of handles");
}
static uint32_t hidx(uint32_t h) { return h >> 15; }
KObject *handle_get(uint32_t h) {
    static KObject self_thread_obj;
    if (h == H_CUR_THREAD) { self_thread_obj.type = OBJ_THREAD; self_thread_obj.thread = cur_thread(); return &self_thread_obj; }
    if (h == H_CUR_PROCESS) { static KObject proc = {OBJ_PROCESS}; return &proc; }
    uint32_t i = hidx(h);
    if (i == 0 || i >= MAX_HANDLES || g_obj[i].type == OBJ_NONE) return NULL;
    return &g_obj[i];
}
uint32_t handle_dup(uint32_t h) { KObject *o = handle_get(h); return o ? handle_new(o->type, o->p) : 0; }
void handle_close(uint32_t h) {
    uint32_t i = hidx(h);
    if (h == H_CUR_THREAD || h == H_CUR_PROCESS || i == 0 || i >= MAX_HANDLES) return;
    AcquireSRWLockExclusive(&g_hlock); g_obj[i].type = OBJ_NONE; g_obj[i].p = NULL; ReleaseSRWLockExclusive(&g_hlock);
}

/* ================================================================ memory map */
typedef struct Region { uint64_t addr, size; uint32_t type, perm, attr; } Region;
static Region g_reg[16384]; static int g_nreg;

void mem_init(void) {
    g_mem = VirtualAlloc(NULL, GUEST_RESERVE, MEM_RESERVE, PAGE_NOACCESS);
    if (!g_mem) kpanic("cannot reserve %llu GB of address space for the guest", GUEST_RESERVE >> 30);
}
static void reg_remove(uint64_t a, uint64_t s) {  /* carve [a,a+s) out of the region list */
    Region out[16384]; int n = 0; uint64_t e = a + s;
    for (int i = 0; i < g_nreg; i++) {
        Region r = g_reg[i]; uint64_t re = r.addr + r.size;
        if (re <= a || r.addr >= e) { out[n++] = r; continue; }
        if (r.addr < a) { Region l = r; l.size = a - r.addr; out[n++] = l; }
        if (re > e) { Region h = r; h.addr = e; h.size = re - e; out[n++] = h; }
    }
    memcpy(g_reg, out, sizeof(Region) * n); g_nreg = n;
}
static int cmp_reg(const void *a, const void *b) { uint64_t x = ((const Region *)a)->addr, y = ((const Region *)b)->addr; return x < y ? -1 : x > y; }
/* committed 4 KB pages of guest memory, one bit each (the host renderer must not touch uncommitted guest memory:
   GPU mappings can outlive the memory behind them). VirtualQuery is far too slow on a 512 GB reservation. */
static uint8_t *g_commit_bits;
static void commit_mark(uint64_t addr, uint64_t size, int on) {
    if (!g_commit_bits) g_commit_bits = VirtualAlloc(NULL, GUEST_RESERVE >> 15, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    uint64_t p = addr >> 12, e = (addr + size + 0xFFF) >> 12;
    for (; p < e && (p & 7); p++) { if (on) g_commit_bits[p >> 3] |= 1 << (p & 7); else g_commit_bits[p >> 3] &= ~(1 << (p & 7)); }
    if (e - p >= 8) { memset(g_commit_bits + (p >> 3), on ? 0xFF : 0, (e - p) >> 3); p += (e - p) & ~7ULL; }
    for (; p < e; p++) { if (on) g_commit_bits[p >> 3] |= 1 << (p & 7); else g_commit_bits[p >> 3] &= ~(1 << (p & 7)); }
}
/* bytes of guest memory at addr that are committed (up to len) */
uint64_t guest_readable(uint64_t addr, uint64_t len) {
    if (!g_commit_bits || addr >= GUEST_RESERVE) return 0;
    if (len > GUEST_RESERVE - addr) len = GUEST_RESERVE - addr;
    uint64_t p = addr >> 12, e = (addr + len + 0xFFF) >> 12;
    for (; p < e; p++) {
        if ((p & 7) == 0 && e - p >= 8 && g_commit_bits[p >> 3] == 0xFF) { p += 7; continue; }
        if (!(g_commit_bits[p >> 3] & (1 << (p & 7)))) { uint64_t n = (p << 12) > addr ? (p << 12) - addr : 0; return n < len ? n : len; }
    }
    return len;
}
/* ================================================================ write tracking of a few guest ranges (pitch-linear
   textures: glyph atlases the CPU writes rarely; vk.c hashed 20 MB of them every frame). ktrack_arm() makes the range
   read-only and clears its dirty flag; the first write faults, on_fault() sets the flag and makes that page writable
   again. Anything that could bypass the fault (a kernel-mode write such as ReadFile, a remap or decommit that resets
   the protection) calls ktrack_touch() first, which marks the overlapping ranges dirty and drops their protection. */
#define KTRACK_MAX 32
typedef struct { volatile uint64_t lo, hi; volatile LONG dirty, armed; } KTrack;
static KTrack g_kt[KTRACK_MAX];
static SRWLOCK g_ktlock = SRWLOCK_INIT;
static volatile LONG64 g_kt_faults;
int ktrack_arm(uint64_t addr, uint64_t size) {      /* returns a slot, or -1 (caller falls back to hashing) */
    uint64_t lo = addr & ~0xFFFULL, hi = (addr + size + 0xFFF) & ~0xFFFULL;
    if (lo != addr || hi != addr + size) return -1;   /* only whole pages: a shared page would fault on other data */
    AcquireSRWLockExclusive(&g_ktlock);
    int k, freek = -1;
    for (k = 0; k < KTRACK_MAX; k++) { if (g_kt[k].lo == lo && g_kt[k].hi == hi) break; if (!g_kt[k].hi && freek < 0) freek = k; }
    if (k == KTRACK_MAX) { if (freek < 0) { ReleaseSRWLockExclusive(&g_ktlock); return -1; } k = freek; g_kt[k].lo = lo; g_kt[k].hi = hi; }
    g_kt[k].dirty = 0;
    DWORD old;
    g_kt[k].armed = VirtualProtect(g_mem + lo, hi - lo, PAGE_READONLY, &old) ? 1 : 0;
    if (!g_kt[k].armed) { g_kt[k].lo = g_kt[k].hi = 0; k = -1; }
    ReleaseSRWLockExclusive(&g_ktlock);
    return k;
}
/* 1 = range unchanged since ktrack_arm() (slot still describes addr/size), 0 = must be re-checked */
int ktrack_clean(int k, uint64_t addr, uint64_t size) {
    if (k < 0 || k >= KTRACK_MAX) return 0;
    return g_kt[k].lo == addr && g_kt[k].hi == addr + size && g_kt[k].armed && !g_kt[k].dirty;
}
void ktrack_touch(uint64_t addr, uint64_t size) {
    if (!size) return;
    AcquireSRWLockExclusive(&g_ktlock);
    for (int k = 0; k < KTRACK_MAX; k++)
        if (g_kt[k].hi && g_kt[k].lo < addr + size && addr < g_kt[k].hi) {
            DWORD old; g_kt[k].dirty = 1;
            if (g_kt[k].armed) VirtualProtect(g_mem + g_kt[k].lo, g_kt[k].hi - g_kt[k].lo, PAGE_READWRITE, &old);
            g_kt[k].armed = 0;
        }
    ReleaseSRWLockExclusive(&g_ktlock);
}
long long ktrack_faults(void) { return (long long)g_kt_faults; }
static int ktrack_fault(uint64_t g) {   /* from on_fault, for a write: 1 if g is in a tracked range (handled) */
    for (int k = 0; k < KTRACK_MAX; k++) {
        uint64_t lo = g_kt[k].lo, hi = g_kt[k].hi;
        if (hi && g >= lo && g < hi) {
            DWORD old; g_kt[k].dirty = 1; InterlockedIncrement64(&g_kt_faults);
            return VirtualProtect(g_mem + (g & ~0xFFFULL), 0x1000, PAGE_READWRITE, &old) ? 1 : 0;
        }
    }
    return 0;
}

void mem_map(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm, int commit) {
    if (!size) return;
    ktrack_touch(addr, size);
    AcquireSRWLockExclusive(&g_klock);
    reg_remove(addr, size);
    g_reg[g_nreg++] = (Region){addr, size, type, perm, 0};
    qsort(g_reg, g_nreg, sizeof(Region), cmp_reg);
    ReleaseSRWLockExclusive(&g_klock);
    if (commit && !VirtualAlloc(g_mem + addr, size, MEM_COMMIT, PAGE_READWRITE))
        kpanic("commit failed at %#llx size %#llx (err %lu)", (unsigned long long)addr, (unsigned long long)size, GetLastError());
    if (commit) commit_mark(addr, size, 1);
}
void mem_unmap(uint64_t addr, uint64_t size) {
    if (!size) return;
    ktrack_touch(addr, size);
    AcquireSRWLockExclusive(&g_klock); reg_remove(addr, size); ReleaseSRWLockExclusive(&g_klock);
    VirtualFree(g_mem + addr, size, MEM_DECOMMIT);
    commit_mark(addr, size, 0);
}
int mem_query(uint64_t addr, uint64_t *base, uint64_t *size, uint32_t *type, uint32_t *perm, uint32_t *attr) {
    AcquireSRWLockShared(&g_klock);
    uint64_t lo = 0, hi = GUEST_RESERVE;
    for (int i = 0; i < g_nreg; i++) {
        Region *r = &g_reg[i];
        if (addr >= r->addr && addr < r->addr + r->size) {
            *base = r->addr; *size = r->size; *type = r->type; *perm = r->perm; *attr = r->attr;
            ReleaseSRWLockShared(&g_klock); return 1; }
        if (r->addr + r->size <= addr && r->addr + r->size > lo) lo = r->addr + r->size;
        if (r->addr > addr && r->addr < hi) hi = r->addr;
    }
    ReleaseSRWLockShared(&g_klock);
    if (addr >= GUEST_RESERVE) { lo = GUEST_RESERVE; hi = 0; }  /* rest of the 64-bit space: one free/inaccessible block */
    *base = lo; *size = hi - lo; *type = MT_FREE; *perm = PERM_NONE; *attr = 0; return 0;
}
uint64_t mem_alloc_alias(uint64_t size) {
    static uint64_t next = KMAP_REGION_BASE;   /* outside the alias region, which belongs to nn::os VAMM */
    uint64_t a = next; next += (size + 0xFFFFF) & ~0xFFFFFULL; return a;
}

/* ================================================================ threads */
static volatile LONG64 g_next_tid = 0x48;
static uint64_t g_tls_next = TLS_BASE;
uint64_t tls_alloc(void) {
    AcquireSRWLockExclusive(&g_klock);
    uint64_t t = g_tls_next; g_tls_next += 0x200;
    ReleaseSRWLockExclusive(&g_klock);
    if (t + 0x200 > TLS_BASE + TLS_SIZE) kpanic("out of TLS slots");
    memset(g_mem + t, 0, 0x200);
    return t;
}
static KThread *g_threads[512]; static int g_nthreads;   /* every guest thread, for diagnostics */
KThread *thread_create(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core) {
    KThread *t = calloc(1, sizeof *t);
    t->entry = entry; t->arg = arg; t->stack_top = stack_top; t->prio = prio;
    t->core = (core >= 0 && core < 4) ? core : 0;   /* -2: the process default (core 0) */
    t->core_mask = 1ull << t->core;
    t->id = (uint64_t)InterlockedIncrement64(&g_next_tid);
    t->tls = tls_alloc();
    t->done_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    t->wake_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    t->cancel_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    t->ctx.tpidrro = t->tls; t->ctx.user = t; t->active = &t->ctx;
    AcquireSRWLockExclusive(&g_klock);
    if (g_nthreads < 512) g_threads[g_nthreads++] = t;
    ReleaseSRWLockExclusive(&g_klock);
    return t;
}
static DWORD WINAPI thread_main(LPVOID p) {
    KThread *t = p; t_self = t;
    Ctx *c = &t->ctx;
    c->x[0] = t->arg; c->x[31] = t->stack_top; c->x[30] = 0;
    klog("thread %llu start: entry %#llx arg %#llx stack %#llx prio %d", (unsigned long long)t->id,
         (unsigned long long)t->entry, (unsigned long long)t->arg, (unsigned long long)t->stack_top, t->prio);
    rt_call(c, t->entry);
    klog("thread %llu returned from entry", (unsigned long long)t->id);
    SetEvent(t->done_event);
    return 0;
}
void thread_start(KThread *t) {
    t->host = CreateThread(NULL, 256u << 20, thread_main, t, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t->host) kpanic("CreateThread failed");
}

/* ================================================================ events */
uint32_t event_create(const char *name, int signaled) {
    KEvent *e = calloc(1, sizeof *e);
    e->ev = CreateEventA(NULL, TRUE, signaled ? TRUE : FALSE, NULL);
    snprintf(e->name, sizeof e->name, "%s", name);
    return handle_new(OBJ_EVENT, e);
}
void event_signal(uint32_t h) { KObject *o = handle_get(h); if (o && o->type == OBJ_EVENT) SetEvent(o->event->ev); }

/* shared memory objects created by services (the game maps them with svcMapSharedMemory) */
uint32_t shmem_create(const char *name, uint64_t size) {
    KShmem *m = calloc(1, sizeof *m); m->size = size; m->host = calloc(1, size);
    snprintf(m->name, sizeof m->name, "%s", name);
    return handle_new(OBJ_SHMEM, m);
}

/* ================================================================ arbitration (mutex / condvar / address) */
#define HANDLE_WAIT_MASK 0x40000000u
static KThread *g_waiters;   /* singly linked list of all arbitration waiters, protected by g_klock */

static void waiter_add(KThread *t) { t->next_waiter = g_waiters; g_waiters = t; }
static void waiter_del(KThread *t) {
    for (KThread **pp = &g_waiters; *pp; pp = &(*pp)->next_waiter) if (*pp == t) { *pp = t->next_waiter; return; }
}
static int has_waiters(int kind, uint64_t key) {
    for (KThread *w = g_waiters; w; w = w->next_waiter) if (w->waiting_on == kind && (kind == 1 ? w->wait_addr : w->wait_key) == key) return 1;
    return 0;
}
static KThread *best_waiter(int kind, uint64_t key) {
    KThread *best = NULL;
    for (KThread *w = g_waiters; w; w = w->next_waiter)
        if (w->waiting_on == kind && (kind == 1 ? w->wait_addr : (kind == 2 ? w->wait_key : w->wait_addr)) == key)
            if (!best || w->prio < best->prio) best = w;
    return best;
}
static void wake(KThread *t, LONG result) { waiter_del(t); t->waiting_on = 0; t->wake_result = result; t->woke = 1; SetEvent(t->wake_event); }

/* lock must be held: hand the mutex at `addr` to the next waiter, or clear it */
static void mutex_release_locked(uint64_t addr) {
    KThread *w = best_waiter(1, addr);
    uint32_t *p = (uint32_t *)(g_mem + addr);
    if (!w) { __atomic_store_n(p, 0, __ATOMIC_SEQ_CST); return; }
    waiter_del(w);
    uint32_t nv = w->wait_tag | (has_waiters(1, addr) ? HANDLE_WAIT_MASK : 0);
    __atomic_store_n(p, nv, __ATOMIC_SEQ_CST);
    w->waiting_on = 0; w->wake_result = 0; w->woke = 1; SetEvent(w->wake_event);
}
/* lock must be held. The guest locks and unlocks mutexes with atomics outside the kernel lock, so every kernel-side
 * change of a mutex word has to be a compare-and-swap: either take the free mutex for `tag` (returns 1) or set the
 * waiters bit on the held one so its owner's unlock goes through svcArbitrateUnlock (returns 0). */
static int mutex_take_or_mark(uint64_t addr, uint32_t tag) {
    uint32_t *p = (uint32_t *)(g_mem + addr);
    uint32_t v = __atomic_load_n(p, __ATOMIC_SEQ_CST);
    for (;;) {
        if (v == 0) { if (__atomic_compare_exchange_n(p, &v, tag, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 1; continue; }
        if (v & HANDLE_WAIT_MASK) return 0;
        if (__atomic_compare_exchange_n(p, &v, v | HANDLE_WAIT_MASK, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
    }
}
static uint32_t wait_self(KThread *t, int64_t timeout_ns) {
    /* returns the result set by the waker, or R_TIMEOUT. wake_event can still be signalled from an
     * earlier wake that was consumed without waiting; such a stale wake (woke == 0) just restarts the wait, so an
     * infinite wait never reports a timeout. */
    ULONGLONG deadline = timeout_ns < 0 ? 0 : GetTickCount64() + (ULONGLONG)((timeout_ns + 999999) / 1000000);
    /* only svcWaitSynchronization is cancellable (svcCancelSynchronization); arbitration waits ignore it */
    for (;;) {
        DWORD ms = INFINITE;
        if (timeout_ns >= 0) { ULONGLONG now = GetTickCount64(); ms = now >= deadline ? 0 : (DWORD)(deadline - now); }
        DWORD r = WaitForSingleObject(t->wake_event, ms);
        AcquireSRWLockExclusive(&g_klock);
        if (t->woke) { t->woke = 0; uint32_t res = (uint32_t)t->wake_result; ReleaseSRWLockExclusive(&g_klock); return res; }
        if (r == WAIT_OBJECT_0 && (timeout_ns < 0 || GetTickCount64() < deadline)) { ReleaseSRWLockExclusive(&g_klock); continue; }
        waiter_del(t); t->waiting_on = 0;
        ReleaseSRWLockExclusive(&g_klock);
        return R_TIMEOUT;
    }
}
static uint32_t svc_arbitrate_lock(uint32_t owner, uint64_t addr, uint32_t tag) {
    KThread *t = cur_thread();
    AcquireSRWLockExclusive(&g_klock);
    uint32_t v = __atomic_load_n((uint32_t *)(g_mem + addr), __ATOMIC_SEQ_CST);
    if (v != (owner | HANDLE_WAIT_MASK)) { ReleaseSRWLockExclusive(&g_klock); return 0; }
    t->waiting_on = 1; t->wait_addr = addr; t->wait_tag = tag; t->woke = 0; waiter_add(t);
    ReleaseSRWLockExclusive(&g_klock);
    return wait_self(t, -1);
}
static uint32_t svc_arbitrate_unlock(uint64_t addr) {
    AcquireSRWLockExclusive(&g_klock); mutex_release_locked(addr); ReleaseSRWLockExclusive(&g_klock); return 0;
}
static uint32_t svc_wait_condvar(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    KThread *t = cur_thread();
    AcquireSRWLockExclusive(&g_klock);
    mutex_release_locked(mutex);
    t->waiting_on = 2; t->wait_key = key; t->wait_addr = mutex; t->wait_tag = tag; t->woke = 0; waiter_add(t);
    __atomic_store_n((uint32_t *)(g_mem + key), 1, __ATOMIC_SEQ_CST);
    ReleaseSRWLockExclusive(&g_klock);
    if (timeout == 0) {
        AcquireSRWLockExclusive(&g_klock);
        if (!t->woke) { waiter_del(t); t->waiting_on = 0; ReleaseSRWLockExclusive(&g_klock); return R_TIMEOUT; }
        ReleaseSRWLockExclusive(&g_klock);
    }
    /* Signalled: the mutex was handed to us (result 0). Timed out or cancelled: we are off every wait list and do
     * NOT own the mutex - like the real kernel; the SDK locks it again itself after a timeout, so taking it here
     * would make the thread wait on a mutex it already owns. */
    return wait_self(t, timeout);
}
static uint32_t svc_signal_condvar(uint64_t key, int32_t count) {
    AcquireSRWLockExclusive(&g_klock);
    int n = 0;
    while (count <= 0 || n < count) {
        KThread *w = best_waiter(2, key);
        if (!w) break;
        n++;
        waiter_del(w);
        if (mutex_take_or_mark(w->wait_addr, w->wait_tag)) { w->waiting_on = 0; w->wake_result = 0; w->woke = 1; SetEvent(w->wake_event); }
        else { w->waiting_on = 1; waiter_add(w); }
    }
    if (!has_waiters(2, key)) __atomic_store_n((uint32_t *)(g_mem + key), 0, __ATOMIC_SEQ_CST);
    ReleaseSRWLockExclusive(&g_klock);
    return 0;
}
static uint32_t svc_wait_for_address(uint64_t addr, uint32_t type, int32_t value, int64_t timeout) {
    KThread *t = cur_thread();
    AcquireSRWLockExclusive(&g_klock);
    int32_t *p = (int32_t *)(g_mem + addr);
    int32_t v = __atomic_load_n(p, __ATOMIC_SEQ_CST);
    int wait;
    if (type == 0) wait = v < value;                                    /* WaitIfLessThan */
    else if (type == 1) { wait = v < value; if (wait) __atomic_store_n(p, v - 1, __ATOMIC_SEQ_CST); } /* DecrementAndWaitIfLessThan */
    else if (type == 2) wait = v == value;                              /* WaitIfEqual */
    else { ReleaseSRWLockExclusive(&g_klock); return R_INVALID_ENUM; }
    if (!wait) { ReleaseSRWLockExclusive(&g_klock); return R_INVALID_STATE; }
    if (timeout == 0) { ReleaseSRWLockExclusive(&g_klock); return R_TIMEOUT; }
    t->waiting_on = 3; t->wait_addr = addr; t->woke = 0; waiter_add(t);
    t->st_waits++;
    ReleaseSRWLockExclusive(&g_klock);
    uint32_t wr = wait_self(t, timeout);
    if (wr == 0) t->st_wakes++;
    return wr;
}
static volatile LONG64 g_st_signal[3];
static uint32_t svc_signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    if (type < 3) g_st_signal[type]++;
    AcquireSRWLockExclusive(&g_klock);
    int32_t *p = (int32_t *)(g_mem + addr);
    int32_t v = __atomic_load_n(p, __ATOMIC_SEQ_CST);
    if (type == 1) { if (v != value) { ReleaseSRWLockExclusive(&g_klock); return R_INVALID_STATE; } __atomic_store_n(p, v + 1, __ATOMIC_SEQ_CST); }
    else if (type == 2) {
        if (v != value) { ReleaseSRWLockExclusive(&g_klock); return R_INVALID_STATE; }
        int nw = 0; for (KThread *w = g_waiters; w; w = w->next_waiter) if (w->waiting_on == 3 && w->wait_addr == addr) nw++;
        int32_t nv = v;
        if (count <= 0) nv = nw > 0 ? v - 2 : v + 1;     /* Horizon: waking every waiter subtracts 2 */
        else nv = nw == 0 ? v + 1 : (nw <= count ? v - 1 : v);
        __atomic_store_n(p, nv, __ATOMIC_SEQ_CST);
    } else if (type != 0) { ReleaseSRWLockExclusive(&g_klock); return R_INVALID_ENUM; }
    int n = 0;
    while (count <= 0 || n < count) { KThread *w = best_waiter(3, addr); if (!w) break; wake(w, 0); n++; }
    ReleaseSRWLockExclusive(&g_klock);
    return 0;
}

/* ================================================================ WaitSynchronization */
static uint32_t svc_wait_sync(Ctx *c, uint64_t handles_ptr, int32_t count, int64_t timeout) {
    KThread *t = cur_thread();
    HANDLE hs[65]; int n = 0;
    if (count < 0 || count > 64) return R_OUT_OF_RANGE;
    for (int i = 0; i < count; i++) {
        uint32_t h = RD32(handles_ptr + 4 * i);
        KObject *o = handle_get(h);
        if (!o) return R_INVALID_HANDLE;
        if (o->type == OBJ_EVENT) hs[n++] = o->event->ev;
        else if (o->type == OBJ_THREAD) hs[n++] = o->thread->done_event;
        else { klog("WaitSynchronization on unsupported object type %d (handle %#x)", o->type, h); return R_INVALID_HANDLE; }
    }
    if (InterlockedExchange(&t->cancelled, 0)) return R_CANCELLED;
    hs[n] = t->cancel_event;
    DWORD ms = timeout < 0 ? INFINITE : (DWORD)((timeout + 999999) / 1000000);
    DWORD r = WaitForMultipleObjects(n + 1, hs, FALSE, ms);
    if (r == WAIT_TIMEOUT) return R_TIMEOUT;
    if (r == WAIT_OBJECT_0 + (DWORD)n) { ResetEvent(t->cancel_event); return R_CANCELLED; }
    if (r >= WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + (DWORD)n) { c->x[1] = r - WAIT_OBJECT_0; return 0; }
    kpanic("WaitForMultipleObjects failed: %lu", GetLastError());
}

/* ================================================================ SVC dispatch */
static uint64_t g_heap_size;
static const char *svc_name(uint32_t n) {
    static const char *t[0x80] = {[1]="SetHeapSize",[2]="SetMemoryPermission",[3]="SetMemoryAttribute",[4]="MapMemory",
        [5]="UnmapMemory",[6]="QueryMemory",[7]="ExitProcess",[8]="CreateThread",[9]="StartThread",[0xA]="ExitThread",
        [0xB]="SleepThread",[0xC]="GetThreadPriority",[0xD]="SetThreadPriority",[0xE]="GetThreadCoreMask",
        [0xF]="SetThreadCoreMask",[0x10]="GetCurrentProcessorNumber",[0x11]="SignalEvent",[0x12]="ClearEvent",
        [0x13]="MapSharedMemory",[0x14]="UnmapSharedMemory",[0x15]="CreateTransferMemory",[0x16]="CloseHandle",
        [0x17]="ResetSignal",[0x18]="WaitSynchronization",[0x19]="CancelSynchronization",[0x1A]="ArbitrateLock",
        [0x1B]="ArbitrateUnlock",[0x1C]="WaitProcessWideKeyAtomic",[0x1D]="SignalProcessWideKey",[0x1E]="GetSystemTick",
        [0x1F]="ConnectToNamedPort",[0x20]="SendSyncRequestLight",[0x21]="SendSyncRequest",[0x22]="SendSyncRequestWithUserBuffer",
        [0x24]="GetProcessId",[0x25]="GetThreadId",[0x26]="Break",[0x27]="OutputDebugString",[0x28]="ReturnFromException",
        [0x29]="GetInfo",[0x2C]="MapPhysicalMemory",[0x2D]="UnmapPhysicalMemory",[0x32]="SetThreadActivity",
        [0x33]="GetThreadContext3",[0x34]="WaitForAddress",[0x35]="SignalToAddress",[0x5F]="FlushProcessDataCache"};
    return n < 0x80 && t[n] ? t[n] : "?";
}
#define QUIET(n) ((n) == 0x1A || (n) == 0x1B || (n) == 0x1C || (n) == 0x1D || (n) == 0x1E || (n) == 0x21 || (n) == 0x18 || (n) == 0xB || (n) == 0x34 || (n) == 0x35 || (n) == 0x16)

void guest_backtrace_pub(Ctx *c);
static void guest_backtrace(Ctx *c) {
    /* guest backtrace through the frame-pointer chain: [fp] = previous fp, [fp+8] = return address */
    uint64_t fp = c->x[29];
    klog("  guest backtrace: lr %#llx", (unsigned long long)c->x[30]);
    for (int d = 0; d < 24 && fp > 0x1000 && fp < GUEST_RESERVE; d++) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(g_mem + fp, &mi, sizeof mi) || mi.State != MEM_COMMIT) break;
        uint64_t ret = RD64(fp + 8), nfp = RD64(fp);
        const RtFunc *f = func_floor(ret - 4);
        klog("    #%-2d %#llx  (in f_%llx)", d, (unsigned long long)ret, f ? (unsigned long long)f->addr : 0ULL);
        if (nfp <= fp) break;
        fp = nfp;
    }
}

/* watchdog: after SSBU_WATCHDOG seconds, show where every guest thread is (blocking SVC + registers + backtrace) */
void kdump_threads(void) {
    klog("==== guest threads: %d ==== SignalToAddress by type: %lld %lld %lld", g_nthreads,
         (long long)g_st_signal[0], (long long)g_st_signal[1], (long long)g_st_signal[2]);
    for (int i = 0; i < g_nthreads; i++) {
        KThread *t = g_threads[i];
        DWORD st = WaitForSingleObject(t->done_event, 0);
        Ctx *c = t->active ? t->active : &t->ctx;
        klog("-- thread %llu prio %d core %d waits %lld wakes %lld: %s %s (svc %#x) pc~lr %#llx sp %#llx x0 %#llx x1 %#llx x2 %#llx", (unsigned long long)t->id,
             t->prio, t->core, (long long)t->st_waits, (long long)t->st_wakes, st == WAIT_OBJECT_0 ? "EXITED" : "alive", t->in_svc ? "blocked in" : "running guest code",
             t->in_svc, (unsigned long long)c->x[30], (unsigned long long)c->x[31], (unsigned long long)c->x[0],
             (unsigned long long)c->x[1], (unsigned long long)c->x[2]);
        if (st != WAIT_OBJECT_0) guest_backtrace(c);
    }
    klog("==== guest threads end ====");
}
static DWORD WINAPI watchdog_thread(LPVOID p) {
    Sleep((DWORD)(uintptr_t)p * 1000);
    kdump_threads();
    gpu_dump_stats();
    fflush(NULL);
    ExitProcess(3);
}

void rt_svc(Ctx *c, uint32_t n) {
    uint32_t r = 0;
    KThread *t = cur_thread();
    if (t) { t->active = c; t->in_svc = n; }
    if (g_log_svc && !QUIET(n))
        klog("svc %#x %s(x0=%#llx x1=%#llx x2=%#llx x3=%#llx) lr=%#llx", n, svc_name(n), (unsigned long long)c->x[0],
             (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[3], (unsigned long long)c->x[30]);
    switch (n) {
    case 0x01: { /* SetHeapSize(size) -> addr */
        uint64_t sz = c->x[1];
        if (sz & 0x1FFFFF) { r = R_INVALID_SIZE; break; }
        if (sz > g_heap_size) mem_map(HEAP_REGION_BASE + g_heap_size, sz - g_heap_size, MT_HEAP, PERM_RW, 1);
        else if (sz < g_heap_size) mem_unmap(HEAP_REGION_BASE + sz, g_heap_size - sz);
        if (sz) mem_map(HEAP_REGION_BASE, sz, MT_HEAP, PERM_RW, 0);
        g_heap_size = sz; c->x[1] = HEAP_REGION_BASE; break; }
    case 0x02: case 0x03: break;                                   /* SetMemoryPermission / Attribute: no protection on host */
    case 0x04: { /* MapMemory(dst, src, size): src becomes inaccessible, so copy in and copy back on unmap */
        uint64_t dst = c->x[0], src = c->x[1], sz = c->x[2];
        mem_map(dst, sz, MT_STACK, PERM_RW, 1);
        memcpy(g_mem + dst, g_mem + src, sz); break; }
    case 0x05: { uint64_t dst = c->x[0], src = c->x[1], sz = c->x[2];
        memcpy(g_mem + src, g_mem + dst, sz); mem_unmap(dst, sz); break; }
    case 0x06: { /* QueryMemory(out_info, ?, addr) */
        uint64_t base, size; uint32_t type, perm, attr;
        mem_query(c->x[2], &base, &size, &type, &perm, &attr);
        uint64_t o = c->x[0];
        WR64(o, base); WR64(o + 8, size); WR32(o + 16, type); WR32(o + 20, attr); WR32(o + 24, perm);
        WR32(o + 28, 0); WR32(o + 32, 0); WR32(o + 36, 0);
        c->x[1] = 0; break; }
    case 0x07: klog("ExitProcess requested by the guest"); guest_backtrace(c); fflush(NULL); ExitProcess(0);
    case 0x08: { /* CreateThread(entry=x1, arg=x2, stack_top=x3, prio=w4, core=w5) */
        KThread *nt = thread_create(c->x[1], c->x[2], c->x[3], (int32_t)c->x[4], (int32_t)c->x[5]);
        c->x[1] = handle_new(OBJ_THREAD, nt); break; }
    case 0x09: { KObject *o = handle_get((uint32_t)c->x[0]); if (!o || o->type != OBJ_THREAD) { r = R_INVALID_HANDLE; break; }
        thread_start(o->thread); break; }
    case 0x0A: klog("thread %llu ExitThread", (unsigned long long)t->id); SetEvent(t->done_event); ExitThread(0);
    case 0x0B: { int64_t ns = (int64_t)c->x[0];
        if (ns <= 0) SwitchToThread(); else Sleep((DWORD)((ns + 999999) / 1000000)); break; }
    case 0x0C: { KObject *o = handle_get((uint32_t)c->x[1]); c->x[1] = (o && o->type == OBJ_THREAD && o->thread) ? (uint32_t)o->thread->prio : 44; break; }
    case 0x0D: { KObject *o = handle_get((uint32_t)c->x[0]); if (o && o->type == OBJ_THREAD && o->thread) o->thread->prio = (int32_t)c->x[1]; break; }
    case 0x0E: { /* GetThreadCoreMask(handle w2) -> ideal core w1, mask x2 */
        KObject *o = handle_get((uint32_t)c->x[2]); KThread *th = (o && o->type == OBJ_THREAD) ? o->thread : NULL;
        c->x[1] = th ? (uint32_t)th->core : 0; c->x[2] = th ? th->core_mask : 1; break; }
    case 0x0F: { /* SetThreadCoreMask(handle w0, ideal core w1, mask x2): -1 don't care, -2 process default, -3 no update.
                    Job systems keep one queue per core and ask GetCurrentProcessorNumber which one is theirs, so the
                    ideal core must be remembered (all threads answering 0 left the core 1/2 queues unserved). */
        KObject *o = handle_get((uint32_t)c->x[0]); KThread *th = (o && o->type == OBJ_THREAD) ? o->thread : NULL;
        if (!th) { r = R_INVALID_HANDLE; break; }
        int32_t ideal = (int32_t)c->x[1]; uint64_t mask = c->x[2] & 0xF;
        if (mask) th->core_mask = mask;
        if (ideal >= 0 && ideal < 4) th->core = ideal;
        else if (ideal == -2) th->core = 0;
        if (!(th->core_mask >> th->core & 1)) { int k = 0; while (k < 4 && !(th->core_mask >> k & 1)) k++; th->core = k < 4 ? k : 0; }
        break; }
    case 0x10: c->x[0] = t ? (uint32_t)t->core : 0; return;      /* GetCurrentProcessorNumber: the thread's (ideal) core */
    case 0x11: event_signal((uint32_t)c->x[0]); break;
    case 0x12: case 0x17: { KObject *o = handle_get((uint32_t)c->x[0]); if (o && o->type == OBJ_EVENT) ResetEvent(o->event->ev); break; }
    case 0x13: { /* MapSharedMemory(handle, addr, size, perm) */
        KObject *o = handle_get((uint32_t)c->x[0]); if (!o || o->type != OBJ_SHMEM) { r = R_INVALID_HANDLE; break; }
        KShmem *s = o->shmem; uint64_t a = c->x[1];
        mem_map(a, s->size, MT_SHARED, PERM_RW, 1);
        if (s->host) { memcpy(g_mem + a, s->host, s->size); free(s->host); s->host = NULL; }
        s->mapped_at = a; klog("shared memory '%s' mapped at %#llx", s->name, (unsigned long long)a);
        if (!strcmp(s->name, "hid")) { void hid_shmem_mapped(uint64_t); g_hid_shmem_guest_dbg = a; hid_shmem_mapped(a); }
        break; }
    case 0x14: break;
    case 0x15: { KTransfer *tm = calloc(1, sizeof *tm); tm->addr = c->x[1]; tm->size = c->x[2];
        c->x[1] = handle_new(OBJ_TRANSFER, tm); break; }
    case 0x16: handle_close((uint32_t)c->x[0]); break;
    case 0x18: r = svc_wait_sync(c, c->x[1], (int32_t)c->x[2], (int64_t)c->x[3]); break;
    case 0x19: { KObject *o = handle_get((uint32_t)c->x[0]); if (o && o->type == OBJ_THREAD && o->thread) {
            InterlockedExchange(&o->thread->cancelled, 1); SetEvent(o->thread->cancel_event); } break; }
    case 0x1A: r = svc_arbitrate_lock((uint32_t)c->x[0], c->x[1], (uint32_t)c->x[2]); break;
    case 0x1B: r = svc_arbitrate_unlock(c->x[0]); break;
    case 0x1C: r = svc_wait_condvar(c->x[0], c->x[1], (uint32_t)c->x[2], (int64_t)c->x[3]); break;
    case 0x1D: r = svc_signal_condvar(c->x[0], (int32_t)c->x[1]); break;
    case 0x1E: c->x[0] = ticks_now(); return;
    case 0x1F: { char name[16] = {0}; memcpy(name, g_mem + c->x[1], 12);
        c->x[1] = ipc_connect_named(name); if (!c->x[1]) r = R_NOT_FOUND; break; }
    case 0x21: r = ipc_request(c, (uint32_t)c->x[0]); break;
    case 0x24: c->x[1] = 0x51; break;
    case 0x25: { KObject *o = handle_get((uint32_t)c->x[1]); c->x[1] = (o && o->type == OBJ_THREAD && o->thread) ? o->thread->id : 0; break; }
    case 0x26: { uint64_t reason = c->x[0];
        if (c->x[2] >= 4 && c->x[1]) klog("Break info: %08x", RD32(c->x[1]));
        if (reason & 0x80000000ULL) { klog("svcBreak notification %#llx (ignored)", (unsigned long long)reason); break; }
        guest_backtrace(c);
        kpanic("svcBreak(%#llx, %#llx, %#llx) lr=%#llx", (unsigned long long)reason, (unsigned long long)c->x[1],
               (unsigned long long)c->x[2], (unsigned long long)c->x[30]); }
    case 0x27: { uint64_t sz = c->x[1]; char buf[1024]; if (sz > 1023) sz = 1023; memcpy(buf, g_mem + c->x[0], sz); buf[sz] = 0;
        while (sz && (buf[sz - 1] == '\n' || buf[sz - 1] == '\r')) buf[--sz] = 0;
        klog("guest: %s", buf); break; }
    case 0x28: break;
    case 0x29: { uint32_t id = (uint32_t)c->x[1]; uint64_t sub = c->x[3], v = 0;
        switch (id) {
        case 0: v = 0xF; break;                     case 1: v = 0xFFFFFFFFFFFFFFFFULL; break;
        case 2: v = ALIAS_REGION_BASE; break;       case 3: v = ALIAS_REGION_SIZE; break;
        case 4: v = HEAP_REGION_BASE; break;        case 5: v = HEAP_REGION_SIZE; break;
        case 6: case 21: v = TOTAL_MEMORY; break;    case 7: case 22: v = g_heap_size + 0x10000000ULL; break;
        case 8: v = 0; break;                        case 9: v = 0; break;
        case 10: v = 0; break;                       case 11: v = ((uint64_t)rand() << 32) ^ rand() ^ (sub * 0x9E3779B97F4A7C15ULL); break;
        case 12: v = ADDR_SPACE_BASE; break;         case 13: v = ADDR_SPACE_SIZE; break;
        case 14: v = STACK_REGION_BASE; break;       case 15: v = STACK_REGION_SIZE; break;
        case 16: v = 0x1000000; break;               case 17: v = 0x100000; break;  /* SystemResourceSize from main.npdm */
        case 18: v = 0x01006A800016E000ULL; break;
        case 20: v = 0; break;
        case 0xF0000002: v = ticks_now(); break;
        default: klog("GetInfo unknown id %#x sub %#llx", id, (unsigned long long)sub); r = R_INVALID_ENUM; }
        c->x[1] = v; break; }
    case 0x2C: mem_map(c->x[0], c->x[1], MT_ALIAS, PERM_RW, 1); break;
    case 0x2D: mem_unmap(c->x[0], c->x[1]); break;
    case 0x32: break;
    case 0x34: r = svc_wait_for_address(c->x[0], (uint32_t)c->x[1], (int32_t)c->x[2], (int64_t)c->x[3]); break;
    case 0x35: r = svc_signal_to_address(c->x[0], (uint32_t)c->x[1], (int32_t)c->x[2], (int32_t)c->x[3]); break;
    case 0x5F: break;
    default: kpanic("unimplemented svc %#x (%s) lr=%#llx", n, svc_name(n), (unsigned long long)c->x[30]);
    }
    c->x[0] = r;
    if (t) t->in_svc = 0;
    if (g_log_svc && r && n != 0x18 && n != 0x1C && n != 0x34) klog("svc %#x %s -> result %#x", n, svc_name(n), r);
}

/* ================================================================ write watch (SSBU_CTL "WATCH"): the guest range is made
   read-only; the first writes are logged with the host code address and the guest backtrace, then it is writable again */
static volatile uint64_t g_watch_lo, g_watch_hi; static volatile LONG g_watch_hits;
void kwatch(uint64_t guest, uint64_t len) {
    DWORD old;
    g_watch_lo = guest & ~0xFFFULL; g_watch_hi = (guest + len + 0xFFF) & ~0xFFFULL; g_watch_hits = 0;
    VirtualProtect(g_mem + g_watch_lo, g_watch_hi - g_watch_lo, PAGE_READONLY, &old);
    klog("watch: guest %#llx..%#llx write-protected", (unsigned long long)g_watch_lo, (unsigned long long)g_watch_hi);
}
static void guest_backtrace(Ctx *c);
/* ================================================================ fault reporting */
static LONG WINAPI on_fault(EXCEPTION_POINTERS *e) {
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_STACK_OVERFLOW) {
        uint64_t a = e->ExceptionRecord->NumberParameters > 1 ? e->ExceptionRecord->ExceptionInformation[1] : 0;
        uint64_t g = a - (uint64_t)g_mem;
        if (code == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->ExceptionInformation[0] == 1 && g < GUEST_RESERVE && ktrack_fault(g))
            return EXCEPTION_CONTINUE_EXECUTION;
        KThread *t = cur_thread();
        if (code == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->ExceptionInformation[0] == 1 && g >= g_watch_lo && g < g_watch_hi) {
            uint64_t rip = e->ContextRecord->Rip, img = (uint64_t)GetModuleHandleA(NULL);
            klog("watch: write to %#llx by host exe+%#llx (llvm-symbolizer --obj=ssbu.exe %#llx) thread %llu", (unsigned long long)g,
                 (unsigned long long)(rip - img), (unsigned long long)(0x140000000ULL + rip - img), t ? (unsigned long long)t->id : 0ULL);
            if (t) guest_backtrace(t->active ? t->active : &t->ctx);
            DWORD old;
            VirtualProtect(g_mem + g_watch_lo, g_watch_hi - g_watch_lo, PAGE_READWRITE, &old);
            g_watch_lo = g_watch_hi = 0;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (code == EXCEPTION_STACK_OVERFLOW) kpanic("host stack overflow (guest recursion too deep) thread %llu", t ? (unsigned long long)t->id : 0ULL);
        uint64_t rip = e->ContextRecord->Rip, img = (uint64_t)GetModuleHandleA(NULL);
        if (t) {
            Ctx *c = &t->ctx;
            for (int i = 0; i < 32; i += 4)
                klog("  x%-2d %016llx x%-2d %016llx x%-2d %016llx x%-2d %016llx", i, (unsigned long long)c->x[i], i + 1,
                     (unsigned long long)c->x[i + 1], i + 2, (unsigned long long)c->x[i + 2], i + 3, (unsigned long long)c->x[i + 3]);
            guest_backtrace(c);
        }
        kpanic("guest memory fault: %s guest address %#llx thread %llu; host rip = exe+%#llx (llvm-symbolizer --obj=ssbu.exe %#llx)",
               e->ExceptionRecord->ExceptionInformation[0] ? "write to" : "read from",
               (unsigned long long)g, t ? (unsigned long long)t->id : 0ULL,
               (unsigned long long)(rip - img), (unsigned long long)(0x140000000ULL + rip - img));
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ================================================================ boot */
typedef struct { const char *name; uint64_t base; } ModDesc;
static void load_module(const char *dir, const char *name, uint64_t base) {
    char path[512]; snprintf(path, sizeof path, "%s/%s.bin", dir, name);
    FILE *f = fopen(path, "rb"); if (!f) kpanic("cannot open %s", path);
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    /* segment layout from modules.json is mirrored in a small sidecar written by the build (seg.txt) */
    snprintf(path, sizeof path, "%s/%s.seg", dir, name);
    FILE *s = fopen(path, "r"); if (!s) kpanic("cannot open %s", path);
    unsigned long long to, ts, ro, rs, dO, ds, bss;
    if (fscanf(s, "%llx %llx %llx %llx %llx %llx %llx", &to, &ts, &ro, &rs, &dO, &ds, &bss) != 7) kpanic("bad %s", path);
    fclose(s);
    uint64_t page = 0xFFF;
    mem_map(base + to, (ts + page) & ~page, MT_CODE_STATIC, PERM_RX, 1);
    mem_map(base + ro, (rs + page) & ~page, MT_CODE_STATIC, PERM_R, 1);
    mem_map(base + dO, (ds + bss + page) & ~page, MT_CODE_MUTABLE, PERM_RW, 1);
    if (fread(g_mem + base, 1, (size_t)sz, f) != (size_t)sz) kpanic("short read %s", name);
    fclose(f);
    klog("loaded %-8s at %#011llx (text %#llx, rodata %#llx, data+bss %#llx)", name, (unsigned long long)base, ts, rs, ds + bss);
}

void ipc_init(void);

uint64_t g_hid_shmem_guest_dbg;
/* guest abort(): dump the caller's registers (they still hold the failing check's operands) */
static void hook_abort(Ctx *c) {
    klog("guest abort() called from %#llx", (unsigned long long)c->x[30]);
    for (int i = 0; i < 32; i += 4)
        klog("  x%-2d %016llx x%-2d %016llx x%-2d %016llx x%-2d %016llx", i, (unsigned long long)c->x[i], i + 1,
             (unsigned long long)c->x[i + 1], i + 2, (unsigned long long)c->x[i + 2], i + 3, (unsigned long long)c->x[i + 3]);
    guest_backtrace(c);
    extern uint64_t g_hid_shmem_guest_dbg;
    for (int i = 0; i < 4; i++) klog("  [sp+0x2b0+%02x] %016llx %016llx", i * 16, (unsigned long long)RD64(c->x[31] + 0x2b0 + i * 16),
                                       (unsigned long long)RD64(c->x[31] + 0x2b8 + i * 16));
    if (g_hid_shmem_guest_dbg) for (int i = 0; i < 6; i++) klog("  [hid+0x400+%02x] %016llx %016llx", i * 16,
        (unsigned long long)RD64(g_hid_shmem_guest_dbg + 0x400 + i * 16), (unsigned long long)RD64(g_hid_shmem_guest_dbg + 0x408 + i * 16));
    kpanic("guest abort() from %#llx", (unsigned long long)c->x[30]);
}

#include "gamever.h"
int main(int argc, char **argv) {
    InitializeCriticalSection(&g_logcs);
    /* default paths are relative to the exe (work/build/ssbu.exe -> work/exefs, work/build/ssbu.log) */
    char exedir[MAX_PATH], deflog[MAX_PATH + 16], defdir[MAX_PATH + 16];
    GetModuleFileNameA(NULL, exedir, MAX_PATH);
    char *slash = strrchr(exedir, '\\'); if (slash) *slash = 0;
    snprintf(deflog, sizeof deflog, "%s\\ssbu.log", exedir);
    snprintf(defdir, sizeof defdir, "%s\\..\\exefs", exedir);
    g_logf = fopen(argc > 2 ? argv[2] : deflog, "w"); if (!g_logf) g_logf = stderr;
    const char *dir = argc > 1 ? argv[1] : defdir;
    AddVectoredExceptionHandler(1, on_fault);
    table_init();
    mem_init();
    ipc_init();
    nvn_init();
    rt_override(GV_ABORT, hook_abort, NULL);   /* sdk!abort */
    { void fiber_init(void); fiber_init(); }
    rt_detour(GV_UNWIND_JUMPTO, hook_jumpto);      /* libunwind Registers_arm64::jumpto (C++ exceptions) */
    rt_detour(GV_TERMINATE, hook_terminate);   /* std::__terminate (diagnostics) */
    {   int romfs_init(const char *cfg); char cfg[MAX_PATH + 32];
        snprintf(cfg, sizeof cfg, "%s/../romfs.cfg", exedir);
        if (!romfs_init(cfg)) klog("WARNING: no RomFS; the game will fail when it opens its data"); }
    klog("guest memory reserved at host %p; %u recompiled functions", (void *)g_mem, g_nfuncs);
    load_module(dir, "rtld", 0x07E00000ULL);
    load_module(dir, "main", 0x08000000ULL);
    load_module(dir, "subsdk0", GV_BASE_SUBSDK0);
    load_module(dir, "sdk", GV_BASE_SDK);
    mem_map(TLS_BASE, TLS_SIZE, MT_TLS, PERM_RW, 1);
    /* main thread: stack in the stack region, entry = first module (rtld), x0 = 0, x1 = main thread handle */
    uint64_t stack = STACK_REGION_BASE + STACK_REGION_SIZE - MAIN_STACK_SIZE;
    mem_map(stack, MAIN_STACK_SIZE, MT_STACK, PERM_RW, 1);
    KThread *mt = thread_create(0x07E00000ULL, 0, stack + MAIN_STACK_SIZE, 44, 0);
    uint32_t h = handle_new(OBJ_THREAD, mt);
    mt->ctx.x[1] = h;
    snprintf(mt->name, sizeof mt->name, "MainThread");
    /* x1 must be the handle at entry: patch after thread_main sets x0 */
    mt->arg = 0;
    thread_start(mt);
    if (getenv("SSBU_WATCHDOG")) CreateThread(NULL, 0, watchdog_thread, (LPVOID)(uintptr_t)atoi(getenv("SSBU_WATCHDOG")), 0, NULL);
    /* thread_main overwrites x0 only; x1 keeps the handle */
    WaitForSingleObject(mt->done_event, INFINITE);
    klog("main thread finished");
    return 0;
}

/* ================================================================ MEMDIFF (SSBU_CTL): which guest memory changes?
   First call hashes every committed 4 KB page of every guest region, the second logs the largest changed ranges. */
typedef struct { uint64_t a, h; } KPage;
static KPage *g_kp; static size_t g_nkp;
static uint64_t kpage_hash(const uint8_t *p) {
    const uint64_t *q = (const uint64_t *)p; uint64_t h = 0x9E3779B97F4A7C15ULL;
    for (int i = 0; i < 512; i++) h = (h ^ q[i]) * 0x100000001B3ULL;
    return h;
}
static int cmp_size_desc(const void *x, const void *y) {
    const uint64_t *a = x, *b = y; return a[1] < b[1] ? 1 : a[1] > b[1] ? -1 : 0;
}
uint64_t gpu_guest_to_va(uint64_t g);
/* FIND (SSBU_CTL): every place in readable guest memory holding the same len bytes as at guest address src */
void kfind(uint64_t src, uint32_t len) {
    if (len < 16 || len > 4096) return;
    uint8_t pat[4096]; memcpy(pat, g_mem + src, len);
    int nfound = 0;
    AcquireSRWLockShared(&g_klock);
    for (int i = 0; i < g_nreg; i++) {
        uint64_t a = g_reg[i].addr, end = a + g_reg[i].size;
        while (a < end) {
            MEMORY_BASIC_INFORMATION mi;
            if (!VirtualQuery(g_mem + a, &mi, sizeof mi)) break;
            uint64_t rend = (uint64_t)((uint8_t *)mi.BaseAddress + mi.RegionSize - g_mem); if (rend > end) rend = end;
            if (mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) && !(mi.Protect & PAGE_GUARD))
                for (uint64_t p = a; p + len <= rend; p += 4)
                    if (!memcmp(g_mem + p, pat, 16) && !memcmp(g_mem + p, pat, len)) {
                        if (nfound++ < 40) klog("find: match at guest %#llx gpu va %#llx%s", (unsigned long long)p,
                                               (unsigned long long)gpu_guest_to_va(p), p == src ? " (source)" : "");
                    }
            a = rend;
        }
    }
    ReleaseSRWLockShared(&g_klock);
    klog("find: %d matches of %u bytes from %#llx", nfound, len, (unsigned long long)src);
}
/* FINDQ (SSBU_CTL): 8-byte aligned u64 values in [lo, hi) anywhere in readable guest memory */
void kfindq(uint64_t lo, uint64_t hi) {
    int nfound = 0;
    AcquireSRWLockShared(&g_klock);
    for (int i = 0; i < g_nreg; i++) {
        uint64_t a = g_reg[i].addr, end = a + g_reg[i].size;
        while (a < end) {
            MEMORY_BASIC_INFORMATION mi;
            if (!VirtualQuery(g_mem + a, &mi, sizeof mi)) break;
            uint64_t rend = (uint64_t)((uint8_t *)mi.BaseAddress + mi.RegionSize - g_mem); if (rend > end) rend = end;
            if (mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) && !(mi.Protect & PAGE_GUARD))
                for (uint64_t p = (a + 7) & ~7ULL; p + 8 <= rend; p += 8) {
                    uint64_t v; memcpy(&v, g_mem + p, 8);
                    if (v >= lo && v < hi && nfound++ < 60) klog("findq: %#llx at guest %#llx", (unsigned long long)v, (unsigned long long)p);
                }
            a = rend;
        }
    }
    ReleaseSRWLockShared(&g_klock);
    klog("findq: %d values in [%#llx, %#llx)", nfound, (unsigned long long)lo, (unsigned long long)hi);
}
void kmemdiff(void) {
    AcquireSRWLockShared(&g_klock);
    if (!g_kp) {
        size_t cap = 1 << 20; g_kp = malloc(cap * sizeof *g_kp); g_nkp = 0;
        for (int i = 0; i < g_nreg; i++) {
            uint64_t a = g_reg[i].addr, end = a + g_reg[i].size;
            while (a < end) {
                MEMORY_BASIC_INFORMATION mi;
                if (!VirtualQuery(g_mem + a, &mi, sizeof mi)) break;
                uint64_t rend = (uint64_t)((uint8_t *)mi.BaseAddress + mi.RegionSize - g_mem); if (rend > end) rend = end;
                if (mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) && !(mi.Protect & PAGE_GUARD))
                    for (uint64_t p = a & ~0xFFFULL; p + 0x1000 <= rend; p += 0x1000) {
                        if (g_nkp == cap) { cap *= 2; g_kp = realloc(g_kp, cap * sizeof *g_kp); }
                        g_kp[g_nkp++] = (KPage){p, kpage_hash(g_mem + p)};
                    }
                a = rend;
            }
        }
        klog("memdiff: %zu pages hashed (%llu MB)", g_nkp, (unsigned long long)(g_nkp >> 8));
    } else {
        uint64_t (*rg)[2] = malloc(sizeof *rg * 65536); int nr = 0; uint64_t ra = 0, rl = 0, total = 0;
        for (size_t k = 0; k <= g_nkp; k++) {
            int ch = k < g_nkp && kpage_hash(g_mem + g_kp[k].a) != g_kp[k].h;
            if (ch && rl && g_kp[k].a == ra + rl) { rl += 0x1000; continue; }
            if (rl) { total += rl; if (nr < 65536) { rg[nr][0] = ra; rg[nr][1] = rl; nr++; } rl = 0; }
            if (ch) { ra = g_kp[k].a; rl = 0x1000; }
        }
        qsort(rg, nr, sizeof *rg, cmp_size_desc);
        for (int i = 0; i < nr && i < 80; i++) klog("memdiff: changed guest %#llx size %#llx gpu va %#llx", (unsigned long long)rg[i][0], (unsigned long long)rg[i][1],
                                                     (unsigned long long)gpu_guest_to_va(rg[i][0]));
        klog("memdiff: %d changed ranges, %llu KB", nr, (unsigned long long)(total >> 10));
        free(rg); free(g_kp); g_kp = NULL;
    }
    ReleaseSRWLockShared(&g_klock);
}
void guest_backtrace_pub(Ctx *c) { guest_backtrace(c); }
