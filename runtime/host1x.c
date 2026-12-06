/* host1x.c - the Tegra multimedia engines behind /dev/nvhost-nvdec and /dev/nvhost-vic.
 *
 * Their command buffers are host1x opcode streams. A stream selects a class (SETCLASS) and writes registers;
 * the engines are falcon microcontrollers driven through two "THI" registers: METHOD0 (0x10) selects a method,
 * METHOD1 (0x11) writes its argument. Device addresses in the arguments are IOVAs (>> 8) handed out by
 * MAP_BUFFER (host1x_pin). */
#include <string.h>
#include <stdlib.h>
#include "kernel.h"

/* ---------------------------------------------------------------- IOVA space (32-bit device addresses) */
typedef struct Pin { uint32_t handle, iova, size; uint64_t cpu; } Pin;
static Pin g_pins[4096]; static int g_npins;
static uint32_t g_iova_next = 0x10000000;
static SRWLOCK g_pl = SRWLOCK_INIT;
uint32_t host1x_pin(uint32_t handle, uint64_t cpu, uint32_t size) {
    AcquireSRWLockExclusive(&g_pl);
    uint32_t r = 0;
    for (int i = 0; i < g_npins; i++) if (g_pins[i].handle == handle) { r = g_pins[i].iova; g_pins[i].cpu = cpu; break; }
    if (!r && g_npins < 4096) {
        r = g_iova_next; g_iova_next += (size + 0xFFFF) & ~0xFFFFu;
        g_pins[g_npins++] = (Pin){handle, r, size, cpu};
    }
    ReleaseSRWLockExclusive(&g_pl);
    return r;
}
void host1x_unpin(uint32_t handle) { (void)handle; }   /* addresses stay valid: the same handle gets the same IOVA */
/* device address -> guest address (0 if not pinned) */
uint64_t host1x_translate(uint64_t iova) {
    uint64_t r = 0;
    AcquireSRWLockShared(&g_pl);
    for (int i = 0; i < g_npins; i++) if (iova - g_pins[i].iova < g_pins[i].size) { r = g_pins[i].cpu + (iova - g_pins[i].iova); break; }
    ReleaseSRWLockShared(&g_pl);
    return r;
}

uint64_t host1x_translate(uint64_t iova);
void vp9_execute(const uint32_t *regs, const uint8_t *pi, const uint8_t *probs, const uint8_t *tiles, uint32_t ntiles);
const uint8_t *vp9_picture(uint32_t surf, int *w, int *h);

/* ---------------------------------------------------------------- VIC (video image compositor)
 * Methods: 0x100/0x101 input surface 0 luma/chroma, 0x1C2 config struct, 0x1C8/0x1C9 output luma/chroma, 0xC0
 * EXECUTE. The output surface description is the u64 at config + 0x20: format bits 0-6 (0x1F RGBA8, 0x20 BGRA8,
 * 0x44 NV12), block-linear kind bits 11-14, log2 block height bits 15-18, width-1 bits 32-45, height-1 bits
 * 46-59. */
static uint64_t gob_off(uint32_t x, uint32_t y, uint32_t width_bytes, int bh_log2) {   /* block-linear byte offset */
    uint32_t bh = 1u << bh_log2, gobs_w = (width_bytes + 63) / 64;
    uint32_t gx = x / 64, gy = y / 8;
    uint64_t o = (uint64_t)(gy / bh) * gobs_w * bh * 512 + (uint64_t)gx * bh * 512 + (uint64_t)(gy % bh) * 512;
    x %= 64; y %= 8;
    return o + (x / 32) * 256 + (y / 2) * 64 + ((x % 32) / 16) * 32 + (y % 2) * 16 + (x % 16);
}
static void vic_execute(const uint32_t *reg) {
    uint64_t cfg_a = host1x_translate((uint64_t)reg[0x1C2] << 8);
    if (!cfg_a) return;
    uint64_t oc; memcpy(&oc, g_mem + cfg_a + 0x20, 8);
    uint32_t fmt = oc & 0x7F, bl = (oc >> 11) & 0xF, bh = (oc >> 15) & 0xF;
    uint32_t ow = (uint32_t)((oc >> 32) & 0x3FFF) + 1, oh = (uint32_t)((oc >> 46) & 0x3FFF) + 1;
    { static int nl; if (nl++ < 3) {
        char t[600]; int k = 0; for (int i = 0; i < 0x60 / 8; i++) k += snprintf(t + k, sizeof t - k, " %016llx", ((unsigned long long *)(g_mem + cfg_a))[i]);
        klog("vic: output format %#x %s (block height %u) %ux%u | config:%s", fmt, bl ? "block linear" : "pitch", 1u << bh, ow, oh, t); } }
    int w, h;
    const uint8_t *yuv = vp9_picture(reg[0x100], &w, &h);
    if (!yuv) { static int nm; if (nm++ < 5) klog("vic: no decoded picture for surface %#x", reg[0x100]); return; }
    uint64_t lo = host1x_translate((uint64_t)reg[0x1C8] << 8), co = host1x_translate((uint64_t)reg[0x1C9] << 8);
    if (!lo) return;
    {   /* diagnostic (pitch-linear texture writers): the first distinct output addresses */
        static uint64_t seen[8]; static int ns; int k;
        for (k = 0; k < ns; k++) if (seen[k] == lo) break;
        if (k == ns && ns < 8) { seen[ns++] = lo; klog("vic: writes output luma at guest %#llx chroma %#llx (%ux%u fmt %#x)", (unsigned long long)lo, (unsigned long long)co, ow, oh, fmt); }
    }
    const uint8_t *U = yuv + (size_t)w * h, *V = U + (size_t)(w / 2) * (h / 2);
    if (fmt == 0x44) {                                     /* NV12: luma plane + interleaved UV plane */
        uint32_t pitch = (ow + 255) & ~255u;
        for (uint32_t y = 0; y < oh; y++) {
            const uint8_t *src = yuv + (size_t)(y * h / oh) * w;
            for (uint32_t x = 0; x < ow; x++) {
                uint64_t o = bl ? gob_off(x, y, pitch, bh) : (uint64_t)y * pitch + x;
                g_mem[lo + o] = src[x * w / ow];
            }
        }
        if (co) for (uint32_t y = 0; y < oh / 2; y++) {
            uint32_t sy = y * (h / 2) / (oh / 2);
            for (uint32_t x = 0; x < ow / 2; x++) {
                uint32_t sx = x * (w / 2) / (ow / 2);
                uint64_t o = bl ? gob_off(x * 2, y, pitch, bh) : (uint64_t)y * pitch + x * 2;
                g_mem[co + o] = U[(size_t)sy * (w / 2) + sx]; g_mem[co + o + 1] = V[(size_t)sy * (w / 2) + sx];
            }
        }
    } else if (fmt == 0x1F || fmt == 0x20 || fmt == 0x23) { /* RGBA / BGRA: BT.709 limited range */
        uint32_t pitch = ow * 4;
        for (uint32_t y = 0; y < oh; y++) {
            uint32_t sy = y * h / oh;
            for (uint32_t x = 0; x < ow; x++) {
                uint32_t sx = x * w / ow;
                int Y = yuv[(size_t)sy * w + sx] - 16, Cb = U[(size_t)(sy / 2) * (w / 2) + sx / 2] - 128, Cr = V[(size_t)(sy / 2) * (w / 2) + sx / 2] - 128;
                int r = (298 * Y + 459 * Cr + 128) >> 8, g = (298 * Y - 55 * Cb - 136 * Cr + 128) >> 8, b = (298 * Y + 541 * Cb + 128) >> 8;
                r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
                uint8_t px[4] = {(uint8_t)r, (uint8_t)g, (uint8_t)b, 255};
                if (fmt == 0x20) { px[0] = (uint8_t)b; px[2] = (uint8_t)r; }
                uint64_t o = bl ? gob_off(x * 4, y, pitch, bh) : (uint64_t)y * pitch + x * 4;
                memcpy(g_mem + lo + o, px, 4);
            }
        }
    } else { static int nf; if (nf++ < 3) klog("vic: output format %#x not handled", fmt); }
}

/* ---------------------------------------------------------------- engines */
typedef struct Engine { uint32_t method; uint32_t reg[0x400]; int vic; } Engine;
static Engine g_eng[2] = {{0}, {0, {0}, 1}};
static void engine_method(Engine *e, uint32_t m, uint32_t v) {
    static volatile LONG nlog[2];
    if (InterlockedIncrement(&nlog[e->vic]) <= 40) klog("host1x: %s method %#x = %#x", e->vic ? "vic" : "nvdec", m, v);
    if (m < 0x400) e->reg[m] = v;
    if (!e->vic && m == 0xC0 && getenv("SSBU_VP9_DUMP")) {   /* EXECUTE: capture the frame for offline work */
        static volatile LONG nf; LONG f = InterlockedIncrement(&nf);
        if (f <= 600) {
            char path[MAX_PATH]; snprintf(path, sizeof path, "%s\%04ld.bin", getenv("SSBU_VP9_DUMP"), f);
            FILE *o = fopen(path, "wb");
            if (o) {
                fwrite(e->reg, 4, 0x200, o);                                   /* method values */
                uint64_t pi = host1x_translate((uint64_t)e->reg[0x101] << 8);
                uint8_t z[0x2000] = {0};
                fwrite(pi ? g_mem + pi : z, 1, 0x200, o);                      /* picture info */
                for (int r = 0x170; r < 0x178; r++) {                          /* codec buffers */
                    uint64_t a = e->reg[r] ? host1x_translate((uint64_t)e->reg[r] << 8) : 0;
                    fwrite(a ? g_mem + a : z, 1, 0x1000, o);
                }
                uint32_t bsz = pi ? *(uint32_t *)(g_mem + pi + 0x30) : 0;
                uint64_t bs = host1x_translate((uint64_t)e->reg[0x102] << 8);
                fwrite(&bsz, 4, 1, o); if (bs && bsz < (64u << 20)) fwrite(g_mem + bs, 1, bsz, o);
                fclose(o);
            }
        }
    }
    if (e->vic && m == 0xC0) vic_execute(e->reg);
    if (!e->vic && m == 0xC0 && e->reg[0x80] == 9) {      /* EXECUTE, VP9 */
        uint64_t pi = host1x_translate((uint64_t)e->reg[0x101] << 8), pr = host1x_translate((uint64_t)e->reg[0x170] << 8);
        uint64_t bs = host1x_translate((uint64_t)e->reg[0x102] << 8);
        if (pi && pr && bs) vp9_execute(e->reg, g_mem + pi, g_mem + pr, g_mem + bs, *(uint32_t *)(g_mem + pi + 0x30));
    } else if (!e->vic && m == 0xC0) { static int nc; if (nc++ < 3) klog("host1x: nvdec codec %u not handled", e->reg[0x80]); }
    if (0 && !e->vic && m == 0xC0) {                      /* EXECUTE: dump the picture info + start of the bitstream */
        static volatile LONG nd; if (InterlockedIncrement(&nd) <= 6) {
            uint64_t pi = host1x_translate((uint64_t)e->reg[0x101] << 8), bs = host1x_translate((uint64_t)e->reg[0x102] << 8);
            char t[3000]; int k = 0;
            if (pi) for (int i = 0; i < 0x180 / 4; i++) k += snprintf(t + k, sizeof t - k, "%s%08x", i % 8 ? " " : " |", ((uint32_t *)(g_mem + pi))[i]);
            klog("host1x: nvdec picture info %#llx:%s", (unsigned long long)pi, t);
            k = 0; if (bs) for (int i = 0; i < 64; i++) k += snprintf(t + k, sizeof t - k, " %02x", g_mem[bs + i]);
            klog("host1x: nvdec bitstream %#llx:%s", (unsigned long long)bs, t);
        }
    }
}
static void engine_reg(Engine *e, uint32_t cls, uint32_t off, uint32_t v) {
    if (off == 0x10) { e->method = v; return; }          /* THI METHOD0 */
    if (off == 0x11) { engine_method(e, e->method, v); return; }   /* THI METHOD1 */
    static volatile LONG nlog; if (InterlockedIncrement(&nlog) <= 40) klog("host1x: class %#x reg %#x = %#x", cls, off, v);
}

static SRWLOCK g_runl = SRWLOCK_INIT;
static void host1x_run_locked(int vic, const uint32_t *w, uint32_t n);
void host1x_run(int vic, const uint32_t *w, uint32_t n) {
    AcquireSRWLockExclusive(&g_runl); host1x_run_locked(vic, w, n); ReleaseSRWLockExclusive(&g_runl);
}
static void host1x_run_locked(int vic, const uint32_t *w, uint32_t n) {
    Engine *e = &g_eng[vic];
    uint32_t cls = vic ? 0x5D : 0xF0;
    for (uint32_t i = 0; i < n;) {
        uint32_t x = w[i++], op = x >> 28, off = (x >> 16) & 0xFFF;
        switch (op) {
        case 0: cls = (x >> 6) & 0x3FF; if (x & 0x3F) { uint32_t mask = x & 0x3F; for (int b = 0; b < 6 && i <= n; b++) if (mask >> b & 1) engine_reg(e, cls, off + b, w[i++]); } break;
        case 1: { uint32_t c = x & 0xFFFF; for (uint32_t k = 0; k < c && i < n; k++) engine_reg(e, cls, off + k, w[i++]); break; }
        case 2: { uint32_t c = x & 0xFFFF; for (uint32_t k = 0; k < c && i < n; k++) engine_reg(e, cls, off, w[i++]); break; }
        case 3: { uint32_t mask = x & 0xFFFF; for (int b = 0; b < 16 && i < n; b++) if (mask >> b & 1) engine_reg(e, cls, off + b, w[i++]); break; }
        case 4: engine_reg(e, cls, off, x & 0xFFFF); break;
        default: { static volatile LONG nl; if (InterlockedIncrement(&nl) <= 10) klog("host1x: opcode %u (word %#x) not handled", op, x); return; }
        }
    }
}
