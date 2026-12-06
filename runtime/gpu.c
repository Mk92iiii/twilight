/* gpu.c - GPU address space + command processor.
 *
 * Address space: nvmap handles (size, CPU address) and as-gpu mappings (GPU VA -> handle + offset) give a
 * GPU VA -> guest address translation.
 * Command processor: walks the GPFIFO entries of every submission, decodes method headers (Fermi+ format:
 * method[12:0], subchannel[15:13], count/immediate[28:16], opcode[31:29]) and executes what does not need a
 * renderer: semaphore releases (host class and 3D "report semaphore") and inline uploads to memory.
 * Everything else is counted per class/method so we can see what the renderer will have to implement. */
#include <string.h>
#include <stdlib.h>
#include "kernel.h"
#include "gpu.h"
#include "regs3d.h"
void vk_note_write(uint64_t cpu, uint64_t len);   /* vk.c: guest bytes written by command processing */
void vk_note_submit(void);                        /* vk.c: a new submit starts */

/* ---------------------------------------------------------------- nvmap handles + GPU VA mappings */
typedef struct NvHandle { uint32_t handle; uint32_t size; uint64_t addr; } NvHandle;
typedef struct GpuMap { uint64_t va, size, cpu; } GpuMap;
static NvHandle *g_handles; static uint32_t g_handles_cap;   /* indexed by handle id (ids are sequential, never reused) */
static GpuMap g_maps[16384]; static int g_nmaps;
static SRWLOCK g_mlock = SRWLOCK_INIT;

static NvHandle *find_handle(uint32_t h) {
    return h < g_handles_cap && g_handles[h].handle == h && h ? &g_handles[h] : NULL;
}
void gpu_nvmap_create(uint32_t handle, uint32_t size) {
    AcquireSRWLockExclusive(&g_mlock);
    if (handle >= g_handles_cap) {
        uint32_t nc = g_handles_cap ? g_handles_cap : 8192; while (nc <= handle) nc *= 2;
        g_handles = realloc(g_handles, nc * sizeof *g_handles);
        memset(g_handles + g_handles_cap, 0, (nc - g_handles_cap) * sizeof *g_handles); g_handles_cap = nc;
    }
    g_handles[handle] = (NvHandle){handle, size, 0};
    ReleaseSRWLockExclusive(&g_mlock);
}
void gpu_nvmap_alloc(uint32_t handle, uint64_t addr) {
    AcquireSRWLockExclusive(&g_mlock);
    NvHandle *h = find_handle(handle); if (h) h->addr = addr;
    ReleaseSRWLockExclusive(&g_mlock);
}
uint64_t gpu_nvmap_addr(uint32_t handle) {
    AcquireSRWLockShared(&g_mlock); NvHandle *h = find_handle(handle); uint64_t a = h ? h->addr : 0; ReleaseSRWLockShared(&g_mlock);
    return a;
}
uint32_t gpu_nvmap_size(uint32_t handle) {
    AcquireSRWLockShared(&g_mlock); NvHandle *h = find_handle(handle); uint32_t s = h ? h->size : 0; ReleaseSRWLockShared(&g_mlock);
    return s;
}
/* GPU VA mappings: kept sorted by VA and non-overlapping (a new mapping replaces whatever it covers, splitting
 * older ones, as the GPU page table would), so a lookup is a binary search. UNMAP_BUFFER removes the range that
 * the MAP_BUFFER_EX at that VA covered (sizes remembered per start VA). */
typedef struct MapRec { uint64_t va, size; } MapRec;
static MapRec g_maprec[16384]; static int g_nmaprec;
static int map_find(uint64_t va) {          /* index of the last entry with entry.va <= va, or -1 */
    int lo = 0, hi = g_nmaps - 1, r = -1;
    while (lo <= hi) { int m = (lo + hi) >> 1; if (g_maps[m].va <= va) { r = m; lo = m + 1; } else hi = m - 1; }
    return r;
}
static volatile LONG64 g_stats_map_full, g_stats_map_noaddr, g_stats_remap_miss;
static void map_insert_at(int i, GpuMap m) {
    if (g_nmaps == 16384) { if (!g_stats_map_full++) klog("gpu: WARNING mapping table full, mapping va %#llx dropped", (unsigned long long)m.va); return; }
    memmove(&g_maps[i + 1], &g_maps[i], (g_nmaps - i) * sizeof g_maps[0]); g_maps[i] = m; g_nmaps++;
}
static void map_remove_at(int i) { memmove(&g_maps[i], &g_maps[i + 1], (g_nmaps - i - 1) * sizeof g_maps[0]); g_nmaps--; }
/* make [va, va+size) unmapped */
static void map_clear(uint64_t va, uint64_t size) {
    uint64_t end = va + size;
    int i = map_find(va); if (i < 0) i = 0;
    while (i < g_nmaps && g_maps[i].va < end) {
        GpuMap e = g_maps[i]; uint64_t ee = e.va + e.size;
        if (ee <= va) { i++; continue; }
        if (e.va < va && ee > end) {                       /* split: keep both sides */
            g_maps[i].size = va - e.va;
            map_insert_at(i + 1, (GpuMap){end, ee - end, e.cpu + (end - e.va)});
            return;
        }
        if (e.va < va) { g_maps[i].size = va - e.va; i++; continue; }          /* keep the left part */
        if (ee > end) { g_maps[i] = (GpuMap){end, ee - end, e.cpu + (end - e.va)}; return; }   /* keep the right part */
        map_remove_at(i);                                                      /* fully covered */
    }
}
static void map_add(uint64_t va, uint64_t size, uint64_t cpu) {
    map_clear(va, size);
    map_insert_at(map_find(va) + 1, (GpuMap){va, size, cpu});
}
static void maprec_set(uint64_t va, uint64_t size) {
    for (int i = 0; i < g_nmaprec; i++) if (g_maprec[i].va == va) { g_maprec[i].size = size; return; }
    if (g_nmaprec < 16384) g_maprec[g_nmaprec++] = (MapRec){va, size};
}
static volatile LONG64 g_stats_maps, g_stats_unmaps, g_stats_remaps;
void gpu_as_map(uint64_t va, uint32_t handle, uint64_t offset, uint64_t size) {
    AcquireSRWLockExclusive(&g_mlock);
    NvHandle *h = find_handle(handle);
    if (h && h->addr) {
        if (!size) size = h->size - offset;
        map_add(va, size, h->addr + offset);
        maprec_set(va, size);
        g_stats_maps++;
    } else if (g_stats_map_noaddr++ < 20) klog("gpu: MAP_BUFFER_EX va %#llx handle %u (%s) size %#llx dropped: no memory", (unsigned long long)va, handle,
                                                h ? "no addr" : "unknown", (unsigned long long)size);
    ReleaseSRWLockExclusive(&g_mlock);
}
/* MAP_BUFFER_EX with the remap flag: [base + offset, +size) points again into the memory of the mapping at base */
void gpu_as_remap(uint64_t base, uint64_t offset, uint64_t size) {
    AcquireSRWLockExclusive(&g_mlock);
    int i = map_find(base);
    if (i >= 0 && base - g_maps[i].va < g_maps[i].size) {
        uint64_t cpu = g_maps[i].cpu + (base - g_maps[i].va) + offset;
        int j = map_find(base + offset);
        int same = j >= 0 && base + offset - g_maps[j].va < g_maps[j].size && g_maps[j].cpu + (base + offset - g_maps[j].va) == cpu &&
                   g_maps[j].va + g_maps[j].size >= base + offset + size;
        if (!same && size) map_add(base + offset, size, cpu);
        g_stats_remaps++;
    } else if (g_stats_remap_miss++ < 20) klog("gpu: remap base %#llx +%#llx size %#llx: base not mapped", (unsigned long long)base, (unsigned long long)offset, (unsigned long long)size);
    ReleaseSRWLockExclusive(&g_mlock);
}
void gpu_as_unmap(uint64_t va) {
    AcquireSRWLockExclusive(&g_mlock);
    for (int i = 0; i < g_nmaprec; i++) if (g_maprec[i].va == va) {
        map_clear(va, g_maprec[i].size);
        g_maprec[i] = g_maprec[--g_nmaprec];
        g_stats_unmaps++;
        break;
    }
    ReleaseSRWLockExclusive(&g_mlock);
}
/* GPU VA -> guest address (0 if unmapped) */
uint64_t gpu_translate(uint64_t va) {
    uint64_t r = 0;
    AcquireSRWLockShared(&g_mlock);
    int i = map_find(va);
    if (i >= 0 && va - g_maps[i].va < g_maps[i].size) r = g_maps[i].cpu + (va - g_maps[i].va);
    ReleaseSRWLockShared(&g_mlock);
    return r;
}

/* GPU VA -> guest address plus the number of contiguous bytes available from there */
uint64_t gpu_translate_span(uint64_t va, uint64_t *avail) {
    uint64_t r = 0; *avail = 0;
    AcquireSRWLockShared(&g_mlock);
    int i = map_find(va);
    if (i >= 0 && va - g_maps[i].va < g_maps[i].size) {
        r = g_maps[i].cpu + (va - g_maps[i].va); *avail = g_maps[i].va + g_maps[i].size - va;
        /* following entries that continue both the VA and the guest memory extend the span */
        for (int j = i + 1; j < g_nmaps && g_maps[j].va == g_maps[j - 1].va + g_maps[j - 1].size &&
                            g_maps[j].cpu == g_maps[j - 1].cpu + g_maps[j - 1].size; j++) *avail += g_maps[j].size;
    }
    ReleaseSRWLockShared(&g_mlock);
    return r;
}

/* ---------------------------------------------------------------- render-target clears (CPU) */
/* bytes per pixel of the Maxwell render-target formats we know; 0 = unknown */
static int rt_bpp(uint32_t fmt) {
    switch (fmt) {
    case 0xC0: case 0xC1: case 0xC2: return 16;                              /* RGBA32 F/S/U */
    case 0xC3: case 0xC4: case 0xC5: return 16;                              /* RGBX32 */
    case 0xC6: case 0xC7: case 0xC8: case 0xC9: case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCE: return 8; /* RGBA16, RG32 */
    case 0xCF: case 0xD0: case 0xD1: case 0xD2: case 0xD3: case 0xD4: case 0xD5: case 0xD6: case 0xD7: case 0xD8:
    case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF: case 0xE0: case 0xE1: case 0xE2:
    case 0xE3: case 0xE4: case 0xE5: case 0xE6: case 0xE7: case 0xE9: return 4;
    case 0xE8: case 0xEA: case 0xEB: case 0xEC: case 0xED: case 0xEE: case 0xEF: return 2;
    case 0xF0: case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5: return 1;
    default: return 0;
    }
}
static uint32_t u10(float f) { return (uint32_t)(f <= 0 ? 0 : f >= 1 ? 1023 : f * 1023 + 0.5f); }
static uint8_t unorm8(uint32_t bits) { float f; memcpy(&f, &bits, 4); if (!(f > 0)) return 0; if (f >= 1) return 255; return (uint8_t)(f * 255.0f + 0.5f); }
static uint16_t half(uint32_t bits) {      /* float -> IEEE half (round toward zero, enough for clear values) */
    uint32_t s = (bits >> 16) & 0x8000; int e = (int)((bits >> 23) & 0xFF) - 127 + 15; uint32_t m = bits & 0x7FFFFF;
    if (e <= 0) return (uint16_t)s; if (e >= 31) return (uint16_t)(s | 0x7C00);
    return (uint16_t)(s | (e << 10) | (m >> 13));
}
/* packs the clear colour (4 floats as bits) for a format; returns bpp or 0 if not supported */
static int pack_clear(uint32_t fmt, const uint32_t *c, uint8_t *out) {
    memset(out, 0, 16);
    switch (fmt) {
    case 0xC0: memcpy(out, c, 16); return 16;                                                 /* RGBA32_FLOAT */
    case 0xCA: { uint16_t h[4] = {half(c[0]), half(c[1]), half(c[2]), half(c[3])}; memcpy(out, h, 8); return 8; } /* RGBA16_FLOAT */
    case 0xD7: { for (int i = 0; i < 4; i++) { float f; memcpy(&f, &c[i], 4); f = f < -1 ? -1 : f > 1 ? 1 : f;   /* A8B8G8R8_SNORM */
                     out[i] = (uint8_t)(int8_t)(f * 127.0f + (f < 0 ? -0.5f : 0.5f)); } return 4; }
    case 0xD5: case 0xD6: out[0] = unorm8(c[0]); out[1] = unorm8(c[1]); out[2] = unorm8(c[2]); out[3] = unorm8(c[3]); return 4; /* A8B8G8R8 */
    case 0xCF: case 0xD0: out[0] = unorm8(c[2]); out[1] = unorm8(c[1]); out[2] = unorm8(c[0]); out[3] = unorm8(c[3]); return 4; /* A8R8G8B8 */
    case 0xDE: { uint16_t h[2] = {half(c[0]), half(c[1])}; memcpy(out, h, 4); return 4; }   /* RG16_FLOAT */
    case 0xE5: memcpy(out, c, 4); return 4;                                                   /* R32_FLOAT */
    case 0xD1: { float r, g, b, a; memcpy(&r, &c[0], 4); memcpy(&g, &c[1], 4); memcpy(&b, &c[2], 4); memcpy(&a, &c[3], 4);  /* A2B10G10R10 */
        uint32_t v = u10(r) | u10(g) << 10 | u10(b) << 20 | (uint32_t)(a <= 0 ? 0 : a >= 1 ? 3 : a * 3 + 0.5f) << 30;
        memcpy(out, &v, 4); return 4; }
    case 0xEA: out[0] = unorm8(c[0]); out[1] = unorm8(c[1]); return 2;                        /* RG8 */
    case 0xF3: out[0] = unorm8(c[0]); return 1;                                               /* R8 */
    case 0xF2: { uint16_t h = half(c[0]); memcpy(out, &h, 2); return 2; }                     /* R16_FLOAT */
    default: return 0;
    }
}
static volatile LONG64 g_stats_clears, g_stats_clear_skipped;

/* ---------------------------------------------------------------- shader capture
 * Shaders are recompiled offline (tools/maxwell2glsl.py -> glslang -> SPIR-V), like the NRO modules. At each
 * draw, the programs bound to the 6 pipeline stages (0x800 + 0x10*i: [0] enable bit0 | type bits 4-7,
 * [1] offset from the code base 0x582/0x583) are hashed and, if new, written to work/shaders/<hash>.bin
 * (shader program header 0x50 bytes + code up to the terminating self-branch). */
static char g_shader_dir[MAX_PATH];
static uint64_t g_known_shaders[4096]; static int g_nknown;
static volatile LONG64 g_stats_draws, g_stats_new_shaders;

static uint64_t fnv64(const uint8_t *p, size_t n) {
    uint64_t h = 0xCBF29CE484222325ULL; for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ULL; } return h;
}
/* program size in bytes from the header: code starts at +0x50; instruction groups are 4 words (1 schedule
 * word + 3 instructions) aligned to 32 bytes; the program ends with a branch to itself */
uint64_t guest_readable(uint64_t addr, uint64_t len);
static uint32_t shader_size(uint64_t a, uint64_t avail) {
    const uint64_t SELF_A = 0xE2400FFFFF87000FULL, SELF_B = 0xE2400FFFFF07000FULL;
    const uint8_t *p = g_mem + a;
    uint32_t max = avail > 0x40000 ? 0x40000 : (uint32_t)avail, ok = 0;   /* ok: bytes known to be committed */
    for (uint32_t off = 0x50; off + 8 <= max; off += 8) {
        if (off + 8 > ok) {   /* entering a page not checked yet: stop at uncommitted memory instead of faulting */
            uint64_t pg = ((a + off) & ~0xFFFULL) + 0x1000 - a;
            ok = (uint32_t)(off + guest_readable(a + off, pg - off));
            if (off + 8 > ok) return 0;
        }
        uint64_t inst; memcpy(&inst, p + off, 8);
        if (inst == SELF_A || inst == SELF_B) return off + 8;
    }
    return 0;
}
/* per-address cache of identified programs: a copy of the code, so a draw that binds the same unchanged program finds
   its hash with one memcmp instead of scanning for the end + hashing byte by byte + searching the known list (that
   cost ~2.4 us per draw). Equal bytes up to the stored size mean the same end and the same hash. */
typedef struct { uint64_t a, h; uint32_t size; int type; uint8_t *code; } ShCache;
static ShCache g_shc[1024];
static uint64_t capture_shader(uint64_t va, int stage_type) {
    uint64_t avail, a = gpu_translate_span(va, &avail);
    if (!a) return 0;
    ShCache *c = &g_shc[((a >> 6) ^ (a >> 17)) & 1023];
    if (c->code && c->a == a && c->type == stage_type && c->size <= avail && guest_readable(a, c->size) >= c->size
        && !memcmp(c->code, g_mem + a, c->size)) return c->h;
    uint32_t size = shader_size(a, avail);
    if (!size) { static volatile LONG w; if (InterlockedIncrement(&w) <= 5) klog("gpu: shader at %#llx: no end found", (unsigned long long)va); return 0; }
    uint64_t h = fnv64(g_mem + a, size);
    {   uint8_t *code = realloc(c->code, size);
        if (code) { memcpy(code, g_mem + a, size); *c = (ShCache){a, h, size, stage_type, code}; } }
    for (int i = 0; i < g_nknown; i++) if (g_known_shaders[i] == h) return h;
    if (g_nknown < 4096) g_known_shaders[g_nknown++] = h;
    if (!g_shader_dir[0]) {
        char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
        char *sl = strrchr(exe, '\\'); if (sl) *sl = 0;
        snprintf(g_shader_dir, sizeof g_shader_dir, "%s\\..\\shaders", exe);
        CreateDirectoryA(g_shader_dir, NULL);
    }
    char path[MAX_PATH + 64];
    snprintf(path, sizeof path, "%s\\%016llx.s%d.bin", g_shader_dir, (unsigned long long)h, stage_type);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(g_mem + a, 1, size, f); fclose(f); InterlockedIncrement64(&g_stats_new_shaders); }
    }
    return h;
}
static volatile LONG64 g_stats_slot[2][16][16]; static int g_slot0_logged;
volatile LONG64 g_gt_shcap;   /* profile (QPC ticks): shader identification per draw (capture_shader), printed by vk.c */
static void on_draw(uint32_t *reg, uint64_t *hashes) {
    InterlockedIncrement64(&g_stats_draws);
    LARGE_INTEGER q0, q1; QueryPerformanceCounter(&q0);
    uint64_t base = ((uint64_t)(reg[0x582] & 0xFF) << 32) | reg[0x583];
    for (int i = 0; i < 6; i++) {
        uint32_t cfg = reg[0x800 + 0x10 * i];
        hashes[i] = 0;
        if (!(cfg & 1) && i != 1) continue;              /* stage 1 (vertex B) is always enabled */
        hashes[i] = capture_shader(base + reg[0x801 + 0x10 * i], i == 5 ? 5 : (cfg >> 4) & 0xF);
    }
    QueryPerformanceCounter(&q1); g_gt_shcap += q1.QuadPart - q0.QuadPart;
    {   /* statistics: draws with program slot 0 (vertex A) enabled, and the slot 0/1 types seen */
        uint32_t c0 = reg[0x800], c1 = reg[0x810];
        g_stats_slot[c0 & 1][(c0 >> 4) & 0xF][(c1 >> 4) & 0xF]++;
        if ((c0 & 1) && g_slot0_logged < 10) { g_slot0_logged++;
            klog("gpu: draw with slot 0 enabled: cfg0 %#x prog0 %016llx cfg1 %#x prog1 %016llx", c0, (unsigned long long)hashes[0], c1, (unsigned long long)hashes[1]); }
    }
}

/* surface size in bytes of a render target (block-linear unless pitch) */
static uint64_t rt_size(uint32_t width, uint32_t height, uint32_t tile, int bpp, uint32_t layers) {
    if (tile & 0x1000) return (uint64_t)width * height;          /* pitch linear: width is the pitch in bytes */
    uint32_t bh = 1u << ((tile >> 4) & 0xF), gobs_w = (width * bpp + 63) / 64, blocks_h = (height + 8 * bh - 1) / (8 * bh);
    return (uint64_t)gobs_w * blocks_h * 512 * bh * (layers ? layers : 1);
}

static void clear_rt(uint32_t *reg, uint32_t v) {
    uint32_t mask = (v >> 2) & 0xF, rt = (v >> 6) & 0xF;
    if (!mask || rt >= 8) return;                       /* depth/stencil-only clears: nothing to show yet */
    uint32_t *r = &reg[0x200 + rt * 0x10];
    uint64_t va = ((uint64_t)(r[0] & 0xFF) << 32) | r[1];
    uint32_t fmt = r[4];
    uint8_t px[16]; int bpp = pack_clear(fmt, &reg[0x360], px);
    if (!va || !bpp) {
        InterlockedIncrement64(&g_stats_clear_skipped);
        static uint32_t seen[64]; static volatile LONG nseen;
        int known = 0; for (int i = 0; i < nseen && i < 64; i++) if (seen[i] == fmt) known = 1;
        if (!known && nseen < 64) { seen[nseen++] = fmt; klog("gpu: clear of render-target format %#x not handled", fmt); }
        return;
    }
    uint64_t size = rt_size(r[2], r[3], r[5], bpp, 1), avail;
    uint64_t a = gpu_translate_span(va, &avail);
    if (!a) return;
    if (size > avail) size = avail;
    uint8_t *d = g_mem + a;
    if (mask == 0xF) {                                  /* all channels: plain pattern fill */
        if (bpp == 4) { uint32_t p; memcpy(&p, px, 4); uint32_t *q = (uint32_t *)d; for (uint64_t i = 0; i < size / 4; i++) q[i] = p; }
        else for (uint64_t i = 0; i + bpp <= size; i += bpp) memcpy(d + i, px, bpp);
    } else {                                            /* channel mask: per-channel bytes (8-bit and 16/32-bit-per-channel formats) */
        int cb = (bpp == 16) ? 4 : (bpp == 8 && fmt != 0xCE) ? 2 : (bpp == 4 && (fmt == 0xD5 || fmt == 0xD6 || fmt == 0xCF || fmt == 0xD0)) ? 1 : 0;
        if (!cb) return;
        int swap = (fmt == 0xCF || fmt == 0xD0);
        for (uint64_t i = 0; i + bpp <= size; i += bpp)
            for (int ch = 0; ch < 4; ch++) {
                int src_ch = swap && ch != 3 ? 2 - ch : ch;
                if (mask >> src_ch & 1) memcpy(d + i + ch * cb, px + ch * cb, cb);
            }
    }
    vk_note_write(a, size);                             /* guest bytes changed by command processing (vk.c cb_upload) */
    InterlockedIncrement64(&g_stats_clears);
    {   /* debug: first distinct (target, colour) pairs */
        static struct { uint64_t va; uint32_t c[4]; } seen[24]; static int nseen;
        int k; for (k = 0; k < nseen; k++) if (seen[k].va == va && !memcmp(seen[k].c, &reg[0x360], 16)) break;
        if (k == nseen && nseen < 24) {
            seen[nseen].va = va; memcpy(seen[nseen].c, &reg[0x360], 16); nseen++;
            float f[4]; memcpy(f, &reg[0x360], 16);
            klog("gpu: clear rt%u va %#llx %ux%u fmt %#x tile %#x mask %x colour (%.3f %.3f %.3f %.3f) size %#llx",
                 rt, (unsigned long long)va, r[2], r[3], fmt, r[5], mask, f[0], f[1], f[2], f[3], (unsigned long long)size);
        }
    }
}

/* ---------------------------------------------------------------- command processor */
#define CLASS_3D       0xB197
#define CLASS_COMPUTE  0xB1C0
#define CLASS_I2M      0xA140
#define CLASS_DMA      0xB0B5
#define CLASS_2D       0x902D

typedef struct Channel {
    uint32_t cls[8];                 /* class bound to each subchannel */
    uint32_t reg[8][0x1000];         /* last value written to each method (words) */
    uint32_t shadow[8][0x1000];      /* MME shadow RAM (3D class): tracked method values, replayed on request */
    uint32_t shadow_ctl[8];          /* method 0x49 MME_SHADOW_RAM_CONTROL: 0 track, 1 track with filter, 2 passthrough, 3 replay */
    /* inline-to-memory upload in progress (per subchannel) */
    uint64_t up_dst[8]; uint32_t up_len[8], up_pos[8];
    /* Maxwell macro engine (MME): code memory, macro start positions, the call being collected */
    uint32_t mme_code[0x2000], mme_pos[0x80], mme_up_addr, mme_pos_ptr;
    int mme_pending; uint32_t mme_pending_idx, mme_sub; uint32_t *mme_params; uint32_t mme_nparams, mme_cap;
    CRITICAL_SECTION lock;
    /* 3D draw state */
    GpuUbo ubo[5][18];
    uint32_t topology, instance; int indexed;
    /* statistics (STATS): per-class method counts, gpfifo entries/submits, compute launches, DMA launches */
    volatile LONG64 st_meth[6], st_entries, st_submits, st_launch, st_dma;
    uint32_t st_objs[16]; int st_nobjs;       /* (subchannel << 16 | class) pairs ever bound */
} Channel;
static Channel *g_chan[256];
volatile LONG g_ctrace;   /* CTRACE n (SSBU_CTL): log the next n compute-class methods */
static volatile LONG64 g_stats_macros;
static int g_no_vk = -1;      /* SSBU_NO_VK=1 disables the Vulkan backend */
static void method(Channel *ch, uint32_t sub, uint32_t m, uint32_t v);
static uint64_t g_unknown_methods[8][0x1000 / 64];   /* bitmap: methods seen but not executed, per class slot */
static volatile LONG64 g_stats_semaphores, g_stats_methods, g_stats_entries;

static int class_slot(uint32_t cls) {
    switch (cls) { case CLASS_3D: return 1; case CLASS_COMPUTE: return 2; case CLASS_I2M: return 3;
                   case CLASS_DMA: return 4; case CLASS_2D: return 5; default: return 0; }
}
static const char *class_name(int slot) {
    static const char *n[] = {"host/other", "3D", "compute", "inline-to-memory", "dma-copy", "2D"};
    return n[slot];
}

static volatile LONG64 g_stats_report[32][2]; static int g_query_pixels = -1;
static void sem_write(uint64_t va, uint64_t payload, int long_form) {
    uint64_t a = gpu_translate(va);
    if (!a) { static volatile LONG warned; if (InterlockedIncrement(&warned) <= 5) klog("gpu: semaphore at unmapped VA %#llx", (unsigned long long)va); return; }
    if (long_form) { WR64(a, payload); WR64(a + 8, ticks_now() * 52); }   /* {value, timestamp in ns} */
    else WR32(a, (uint32_t)payload);
    vk_note_write(a, long_form ? 16 : 4);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    InterlockedIncrement64(&g_stats_semaphores);
}

/* ---------------------------------------------------------------- Maxwell macro interpreter (MME)
 * Instruction word: op[2:0] (0 ALU, 1 add-immediate, 2 extract-insert, 3 extract-shift-left-imm,
 * 4 extract-shift-left-reg, 5 read, 7 branch), result op[6:4], exit bit 7, dst[10:8], src_a[13:11],
 * src_b[16:14], immediate[31:14] (signed), ALU op[21:17], bitfield src bit[21:17] size[26:22] dst bit[31:27].
 * Branch: condition bit 4 (0 = zero, 1 = not zero), annul bit 5 (no delay slot). Exit and taken non-annulled
 * branches execute one delay-slot instruction. r0 is always 0; r1 starts with the first parameter. */
typedef struct Mme {
    Channel *ch; uint32_t sub;
    uint32_t r[8], carry, maddr, minc, pc;
    const uint32_t *params; uint32_t np, pi;
    int has_delayed; uint32_t delayed;
} Mme;
static uint32_t mme_fetch(Mme *e) { return e->pi < e->np ? e->params[e->pi++] : 0; }
static void mme_set(Mme *e, uint32_t i, uint32_t v) { if (i) e->r[i] = v; }
static void mme_set_method(Mme *e, uint32_t v) { e->maddr = v & 0xFFF; e->minc = (v >> 12) & 0x3F; }
static void mme_send(Mme *e, uint32_t v) { method(e->ch, e->sub, e->maddr, v); e->maddr = (e->maddr + e->minc) & 0xFFF; }
static void mme_result(Mme *e, uint32_t op, uint32_t dst, uint32_t res) {
    switch (op) {
    case 0: mme_set(e, dst, mme_fetch(e)); break;                                      /* ignore & fetch */
    case 1: mme_set(e, dst, res); break;                                               /* move */
    case 2: mme_set(e, dst, res); mme_set_method(e, res); break;                       /* move & set method */
    case 3: mme_set(e, dst, mme_fetch(e)); mme_send(e, res); break;                    /* fetch & send */
    case 4: mme_set(e, dst, res); mme_send(e, res); break;                             /* move & send */
    case 5: mme_set(e, dst, mme_fetch(e)); mme_set_method(e, res); break;              /* fetch & set method */
    case 6: mme_set(e, dst, res); mme_set_method(e, res); mme_send(e, mme_fetch(e)); break; /* move & set method, fetch & send */
    case 7: mme_set(e, dst, res); mme_set_method(e, res); mme_send(e, (res >> 12) & 0x3F); break; /* move & set method, send */
    }
}
static uint32_t mme_alu(Mme *e, uint32_t op, uint32_t a, uint32_t b) {
    uint64_t r;
    switch (op) {
    case 0: r = (uint64_t)a + b; e->carry = r >> 32; return (uint32_t)r;
    case 1: r = (uint64_t)a + b + e->carry; e->carry = r >> 32; return (uint32_t)r;
    case 2: r = (uint64_t)a - b; e->carry = r < 0x100000000ULL; return (uint32_t)r;
    case 3: r = (uint64_t)a - b - (e->carry ? 0 : 1); e->carry = r < 0x100000000ULL; return (uint32_t)r;
    case 8: return a ^ b;  case 9: return a | b;  case 10: return a & b;
    case 11: return a & ~b; case 12: return ~(a & b);
    default: { static volatile LONG w; if (InterlockedIncrement(&w) <= 5) klog("gpu: mme: unknown ALU op %u", op); return 0; }
    }
}
/* returns 0 when the macro exits */
static int mme_step(Mme *e, int delay_slot) {
    uint32_t base = e->pc, o = e->ch->mme_code[e->pc & 0x1FFF];
    e->pc++;
    if (e->has_delayed) { e->pc = e->delayed; e->has_delayed = 0; }
    uint32_t op = o & 7, rop = (o >> 4) & 7, dst = (o >> 8) & 7, sa = (o >> 11) & 7, sb = (o >> 14) & 7;
    int32_t imm = (int32_t)o >> 14;
    uint32_t bsrc = (o >> 17) & 0x1F, bsize = (o >> 22) & 0x1F, bdst = (o >> 27) & 0x1F, bmask = (1u << bsize) - 1;
    uint32_t A = e->r[sa], B = e->r[sb];
    switch (op) {
    case 0: mme_result(e, rop, dst, mme_alu(e, (o >> 17) & 0x1F, A, B)); break;
    case 1: mme_result(e, rop, dst, A + (uint32_t)imm); break;
    case 2: { uint32_t s = (B >> bsrc) & bmask; uint32_t d = A & ~(bmask << bdst); mme_result(e, rop, dst, d | (s << bdst)); break; }
    case 3: mme_result(e, rop, dst, ((B >> (A & 31)) & bmask) << bdst); break;
    case 4: mme_result(e, rop, dst, ((B >> bsrc) & bmask) << (A & 31)); break;
    case 5: mme_result(e, rop, dst, e->ch->reg[e->sub][(A + (uint32_t)imm) & 0xFFF]); break;
    case 7: {
        int taken = ((o >> 4) & 1) ? A != 0 : A == 0;
        if (taken) {
            uint32_t target = base + (uint32_t)imm;
            if ((o >> 5) & 1) { e->pc = target; return 1; }
            e->delayed = target; e->has_delayed = 1;
            return mme_step(e, 1);
        }
        break; }
    default: { static volatile LONG w; if (InterlockedIncrement(&w) <= 5) klog("gpu: mme: unknown op %u", op); }
    }
    if ((o >> 7) & 1 && !delay_slot) { mme_step(e, 1); return 0; }
    return 1;
}
static void mme_execute(Channel *ch, uint32_t sub, uint32_t idx, const uint32_t *params, uint32_t np) {
    Mme e = {0};
    e.ch = ch; e.sub = sub; e.params = params; e.np = np; e.pi = 1; e.r[1] = np ? params[0] : 0;
    e.pc = ch->mme_pos[idx & 0x7F];
    InterlockedIncrement64(&g_stats_macros);
    for (int steps = 0; steps < 2000000; steps++) if (!mme_step(&e, 0)) return;
    static volatile LONG w;
    if (InterlockedIncrement(&w) <= 2) {
        char line[1200]; int n = 0; uint32_t p0 = ch->mme_pos[idx & 0x7F];
        for (uint32_t i = 0; i < 80 && n < 1100; i++) n += snprintf(line + n, sizeof line - n, "%08x ", ch->mme_code[(p0 + i) & 0x1FFF]);
        n += snprintf(line + n, sizeof line - n, "| params:");
        for (uint32_t i = 0; i < np && i < 8; i++) n += snprintf(line + n, sizeof line - n, " %x", params[i]);
        klog("gpu: mme: macro %u (at %#x) did not exit (pc %#x) code: %s", idx, p0, e.pc, line);
    }
}
static void mme_flush(Channel *ch) {
    if (!ch->mme_pending) return;
    ch->mme_pending = 0;
    mme_execute(ch, ch->mme_sub, (uint32_t)(ch->mme_pending_idx), ch->mme_params, ch->mme_nparams);
}

/* ---------------------------------------------------------------- compute dispatch
 * LAUNCH (0xAF) reads a queue meta data block (QMD v1.7, 64 words) at reg 0xAD << 8: program offset from the code
 * base (0x582/0x583) at word 8, grid at words 12-13, shared memory size word 17, block size words 18-19, constant
 * buffer enable mask word 20 bits 0-7, constant buffers at words 29.. (2 words each: address low, address high
 * bits 0-7 | size bits 15-31). */
static volatile LONG64 g_stats_compute;
static void compute_launch(uint32_t *reg) {
    InterlockedIncrement64(&g_stats_compute);
    uint64_t qa = gpu_translate((uint64_t)reg[0xAD] << 8);
    if (!qa) return;
    uint32_t q[64]; memcpy(q, g_mem + qa, sizeof q);
    GpuCompute c; memset(&c, 0, sizeof c);
    uint64_t base = ((uint64_t)(reg[0x582] & 0xFF) << 32) | reg[0x583];
    c.shader = capture_shader(base + q[8], 6);
    c.grid[0] = q[12] & 0x7FFFFFFF; c.grid[1] = q[13] & 0xFFFF; c.grid[2] = q[13] >> 16;
    c.block[0] = q[18] >> 16; c.block[1] = q[19] & 0xFFFF; c.block[2] = q[19] >> 16;
    c.shared = q[17] & 0x3FFFF;
    c.lmem = q[45] & 0xFFFFF;
    if (c.shader) {   /* compute: save the launch descriptor next to the capture once (maxwell2glsl reads its local memory size) */
        static uint64_t qseen[512]; static int nq; int k;
        for (k = 0; k < nq; k++) if (qseen[k] == c.shader) break;
        if (k == nq && nq < 512) {
            qseen[nq++] = c.shader;
            char path[MAX_PATH + 64];
            snprintf(path, sizeof path, "%s\\%016llx.s6.qmd", g_shader_dir, (unsigned long long)c.shader);
            if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) { FILE *f = fopen(path, "wb"); if (f) { fwrite(q, 1, sizeof q, f); fclose(f); } }
            klog("gpu: compute %016llx qmd: shared %#x local_pos %#x local_neg %#x gpr %u barriers %u", (unsigned long long)c.shader,
                 c.shared, q[45] & 0xFFFFF, q[46] & 0xFFFFF, (q[46] >> 24) & 0x3F, q[45] >> 27);
        }
    }
    for (int i = 0; i < 8; i++) if (q[20] >> i & 1)
        c.cb[i] = (GpuUbo){((uint64_t)(q[30 + 2 * i] & 0xFF) << 32) | q[29 + 2 * i], q[30 + 2 * i] >> 15};
    c.reg = reg;
    {   /* storage buffers of each distinct (program, grid) seen: descriptors {u64 address, u32 size} at c0 + 0x310 */
        static struct { uint64_t sh; uint32_t g; } seen[200]; static int nseen;
        int k; for (k = 0; k < nseen; k++) if (seen[k].sh == c.shader && seen[k].g == c.grid[0]) break;
        if (k == nseen && nseen < 200) {
            seen[nseen].sh = c.shader; seen[nseen].g = c.grid[0]; nseen++;
            char sb[600]; int m = 0;
            uint64_t c0 = c.cb[0].va ? gpu_translate(c.cb[0].va) : 0;
            if (c0) for (int i = 0; i < 8; i++) {
                uint64_t a; uint32_t sz; memcpy(&a, g_mem + c0 + 0x310 + 16 * i, 8); memcpy(&sz, g_mem + c0 + 0x318 + 16 * i, 4);
                if (a) m += snprintf(sb + m, sizeof sb - m, " sb%d=%#llx+%#x", i, (unsigned long long)a, sz);
            }
            uint64_t gp = 0; if (c0) memcpy(&gp, g_mem + c0 + 0x280, 8);
            klog("gpu: compute %016llx grid %u block %ux%ux%u: global ptr %#llx%s", (unsigned long long)c.shader, c.grid[0], c.block[0], c.block[1], c.block[2],
                 (unsigned long long)gp, sb);
        }
    }
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 0) {
        char cbs[400]; int k = 0;
        for (int i = 0; i < 8; i++) if (c.cb[i].size) k += snprintf(cbs + k, sizeof cbs - k, " c%d=%#llx+%#x", i, (unsigned long long)c.cb[i].va, c.cb[i].size);
        klog("gpu: compute %016llx grid %ux%ux%u block %ux%ux%u shared %#x%s", (unsigned long long)c.shader, c.grid[0], c.grid[1], c.grid[2],
             c.block[0], c.block[1], c.block[2], c.shared, cbs);
    }
    if (!g_no_vk) vk_dispatch(&c);
}

static void method(Channel *ch, uint32_t sub, uint32_t m, uint32_t v) {
    InterlockedIncrement64(&g_stats_methods);
    if (m == 0) {                                                       /* SET_OBJECT */
        ch->cls[sub] = v & 0xFFFF;
        uint32_t key = sub << 16 | (v & 0xFFFF); int k;
        for (k = 0; k < ch->st_nobjs; k++) if (ch->st_objs[k] == key) break;
        if (k == ch->st_nobjs && k < 16) ch->st_objs[ch->st_nobjs++] = key;
        return;
    }
    ch->st_meth[class_slot(ch->cls[sub])]++;
    if (g_ctrace > 0 && ch->cls[sub] == CLASS_COMPUTE && InterlockedDecrement(&g_ctrace) >= 0)
        klog("ctrace: sub %u m %#x v %#x", sub, m, v);
    if (m >= 0x1000) return;
    if (m >= 0xE00 && ch->cls[sub] == CLASS_3D) {                       /* macro call: even = start, odd = more params */
        if (!(m & 1)) {
            mme_flush(ch);
            ch->mme_pending = 1; ch->mme_pending_idx = (m - 0xE00) >> 1; ch->mme_sub = sub; ch->mme_nparams = 0;
        }
        if (ch->mme_nparams == ch->mme_cap) {
            ch->mme_cap = ch->mme_cap ? ch->mme_cap * 2 : 256;
            ch->mme_params = realloc(ch->mme_params, ch->mme_cap * 4);
        }
        ch->mme_params[ch->mme_nparams++] = v;
        return;
    }
    if (ch->cls[sub] == CLASS_3D) switch (m) {                          /* macro upload */
        case 0x45: ch->mme_up_addr = v; return;
        case 0x46: ch->mme_code[ch->mme_up_addr++ & 0x1FFF] = v; return;
        case 0x47: ch->mme_pos_ptr = v; return;
        case 0x48: ch->mme_pos[ch->mme_pos_ptr++ & 0x7F] = v; return;
    }
    if (ch->cls[sub] == CLASS_3D) {
        /* MME shadow RAM: NVN brackets temporary state (e.g. the stencil write mask around a clear) with PASSTHROUGH
         * writes, then switches to REPLAY and writes the method again: the GPU then restores the tracked value and
         * ignores the written one */
        if (m == 0x49) ch->shadow_ctl[sub] = v & 3;
        else if (ch->shadow_ctl[sub] == 3) v = ch->shadow[sub][m];
        else if (ch->shadow_ctl[sub] < 2) ch->shadow[sub][m] = v;
    }
    ch->reg[sub][m] = v;
    /* host (channel) methods, valid on any subchannel */
    if (m < 0x40) {
        if (m == 0x07) {   /* SEMAPHORE_D: trigger. operation bits 0-4: 2 = release; bit 24: 4-byte release */
            uint64_t va = ((uint64_t)(ch->reg[sub][0x04] & 0xFF) << 32) | ch->reg[sub][0x05];
            if ((v & 0x1F) == 2) sem_write(va, ch->reg[sub][0x06], !((v >> 24) & 1));
        }
        return;
    }
    uint32_t cls = ch->cls[sub];
    /* inline-to-memory (the same registers exist in the 3D and compute classes) */
    if (m == 0x6C && (cls == CLASS_I2M || cls == CLASS_3D || cls == CLASS_COMPUTE)) {   /* LAUNCH_DMA */
        ch->up_dst[sub] = ((uint64_t)(ch->reg[sub][0x62] & 0xFF) << 32) | ch->reg[sub][0x63];
        ch->up_len[sub] = ch->reg[sub][0x60] * (ch->reg[sub][0x61] ? ch->reg[sub][0x61] : 1);
        ch->up_pos[sub] = 0;
        if (!(v & 1)) { static volatile LONG w; if (InterlockedIncrement(&w) <= 3) klog("gpu: block-linear inline upload not handled yet"); ch->up_len[sub] = 0; }
        return;
    }
    if (m == 0x6D && (cls == CLASS_I2M || cls == CLASS_3D || cls == CLASS_COMPUTE)) {   /* LOAD_INLINE_DATA */
        if (ch->up_pos[sub] < ch->up_len[sub]) {
            uint64_t a = gpu_translate(ch->up_dst[sub] + ch->up_pos[sub]);
            uint32_t n = ch->up_len[sub] - ch->up_pos[sub]; if (n > 4) n = 4;
            if (a) { memcpy(g_mem + a, &v, n); vk_note_write(a, n); }
            ch->up_pos[sub] += n;
        }
        return;
    }
    /* 3D / compute report semaphore: 0x6C0 addr hi, 0x6C1 addr lo, 0x6C2 payload, 0x6C3 control */
    if (m == 0x6C3 && (cls == CLASS_3D || cls == CLASS_COMPUTE)) {
        uint64_t va = ((uint64_t)(ch->reg[sub][0x6C0] & 0xFF) << 32) | ch->reg[sub][0x6C1];
        uint32_t op = v & 3, select = (v >> 23) & 0x1F, short_q = (v >> 28) & 1;
        g_stats_report[select & 31][!short_q]++;
        uint64_t val = 0;
        if (select == 0) val = ch->reg[sub][0x6C2];
        else if (select == 2 && g_query_pixels) val = 0x10000;   /* ZPASS_PIXEL_CNT (occlusion) - SSBU_QUERY_PIXELS=1 test */
        if (op == 0 || op == 2) sem_write(va, val, !short_q);
        return;
    }
    if (m == 0x674 && cls == CLASS_3D) {                                          /* CLEAR_BUFFERS */
        if (!g_no_vk && vk_clear(ch->reg[sub], v)) return;
        clear_rt(ch->reg[sub], v); return;
    }
    if (cls == CLASS_3D) {
        if (m == M3D_DrawEnd) {
            GpuDraw d; memset(&d, 0, sizeof d);
            on_draw(ch->reg[sub], d.shader);
            {   /* probe: transform feedback draws */
                uint32_t *r = ch->reg[sub];
                static volatile LONG64 ntf, nnr; static volatile LONG nlog;
                if (!r[M3D_RasterizeEnable]) InterlockedIncrement64(&nnr);
                if (r[M3D_TfEnable]) {
                    InterlockedIncrement64(&ntf);
                    if (InterlockedIncrement(&nlog) <= 40) {
                        char b[600]; int k = 0;
                        for (int i = 0; i < 4; i++) { uint32_t *t = &r[M3D_TfBufferState + 8 * i], *st = &r[M3D_TfState + 4 * i];
                            if (t[0]) k += snprintf(b + k, sizeof b - k, " [buf%d va %#llx size %#x off %#x stream %u varyings %u stride %u]", i,
                                (unsigned long long)(((uint64_t)(t[1] & 0xFF) << 32) | t[2]), t[3], t[4], st[0], st[1], st[2]); }
                        klog("gpu: tf draw vs %016llx fs %016llx rast %u topo %#x first %u count %u idx %d (tf %lld, no-rast %lld)%s",
                             (unsigned long long)d.shader[1], (unsigned long long)d.shader[5], r[M3D_RasterizeEnable], ch->topology,
                             r[M3D_VertexBufferDrawState], ch->indexed ? r[M3D_IndexBufferCount] : r[M3D_VertexBufferDrawState + 1], ch->indexed, (long long)ntf, (long long)nnr, b);
                    }
                }
            }
            d.reg = ch->reg[sub]; d.ubo = (const GpuUbo (*)[18])ch->ubo; d.topology = ch->topology;
            d.instance = ch->instance; d.indexed = ch->indexed;
            if (!g_no_vk) {
                extern volatile LONG64 g_prof_draw, g_prof_ndraw;
                LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
                vk_draw(&d);
                QueryPerformanceCounter(&t1); g_prof_draw += t1.QuadPart - t0.QuadPart; g_prof_ndraw++;
            }
            ch->indexed = 0;
            return;
        }
        if (m == M3D_DrawBegin) {
            ch->topology = v & 0xFFFF;
            if (v & (1u << 26)) ch->instance++;
            else if (!(v & (1u << 27))) ch->instance = 0;
            return;
        }
        if (m == M3D_IndexBufferCount) { ch->indexed = 1; return; }
        if (m >= M3D_UniformBufferUpdateData && m < M3D_UniformBufferUpdateData + 16) {   /* CB_DATA: inline constant update */
            uint32_t *u = &ch->reg[sub][M3D_UniformBufferState];
            uint64_t va = (((uint64_t)(u[1] & 0xFF) << 32) | u[2]) + u[3];
            uint64_t a = gpu_translate(va);
            if (a) { WR32(a, v); vk_note_write(a, 4); }
            u[3] += 4;
            return;
        }
        if (m >= M3D_UniformBufferBindVertex && m <= M3D_UniformBufferBindFragment && ((m - M3D_UniformBufferBindVertex) & 7) == 0) {
            int stage = (m - M3D_UniformBufferBindVertex) / 8;
            uint32_t slot = (v >> 4) & 0x1F;
            if (slot < 18) {
                uint32_t *u = &ch->reg[sub][M3D_UniformBufferState];
                if (v & 1) ch->ubo[stage][slot] = (GpuUbo){((uint64_t)(u[1] & 0xFF) << 32) | u[2], u[0]};
                else ch->ubo[stage][slot] = (GpuUbo){0, 0};
            }
            return;
        }
        if (m >= M3D_UniformBufferState && m < M3D_UniformBufferState + 4) return;
    }
    /* FIRMWARE_CALL_4: a microcode routine that adjusts registers with no visible effect; it reports completion
     * in MME scratch register 0 (0xD00), which macros poll */
    if (m == 0x8C4 && cls == CLASS_3D) { ch->reg[sub][0xD00] = 1; return; }
    if (m == 0xC0 && cls == CLASS_DMA) {                                          /* LAUNCH_DMA */
        ch->st_dma++;
        uint32_t *r = ch->reg[sub];
        uint64_t src = ((uint64_t)(r[0x100] & 0xFF) << 32) | r[0x101], dst = ((uint64_t)(r[0x102] & 0xFF) << 32) | r[0x103];
        uint32_t len = r[0x106], lines = (v >> 9) & 1 ? r[0x107] : 1;
        int src_pitch = (v >> 7) & 1, dst_pitch = (v >> 8) & 1, remap = (v >> 10) & 1;
        if (src_pitch && dst_pitch && !remap && (v & 3)) {      /* pitch-linear to pitch-linear: line by line */
            uint32_t pin = lines > 1 ? r[0x104] : len, pout = lines > 1 ? r[0x105] : len;
            for (uint32_t y = 0; y < lines; y++) {
                uint64_t ia = 0, oa = 0, ai = 0, ao = 0;
                ia = gpu_translate_span(src + (uint64_t)y * pin, &ai); oa = gpu_translate_span(dst + (uint64_t)y * pout, &ao);
                if (!ia || !oa || ai < len || ao < len) break;
                memmove(g_mem + oa, g_mem + ia, len);
                vk_note_write(oa, len);
            }
        } else {
            static volatile LONG n;
            if (InterlockedIncrement(&n) <= 20)
                klog("gpu: dma copy %#x not handled (%s -> %s%s): %#llx -> %#llx len %u x %u", v, src_pitch ? "pitch" : "block linear",
                     dst_pitch ? "pitch" : "block linear", remap ? ", remap" : "", (unsigned long long)src, (unsigned long long)dst, len, lines);
        }
        return;
    }
    if (m == 0xAF && cls == CLASS_COMPUTE) { ch->st_launch++; compute_launch(ch->reg[sub]); return; }   /* LAUNCH */
    if (m >= 0x60 && m <= 0x63) return;                                          /* inline-to-memory setup */
    if (m >= 0xD00 && m < 0xD20) return;                                         /* MME scratch registers */
    if (m >= 0x360 && m <= 0x368) return;                                        /* clear values */
    int slot = class_slot(cls);
    g_unknown_methods[slot][m / 64] |= 1ULL << (m % 64);
}

static void run_pushbuffer(Channel *ch, uint32_t *pb, uint32_t nwords) {
    uint32_t i = 0;
    while (i < nwords) {
        uint32_t h = pb[i++];
        uint32_t m = h & 0x1FFF, sub = (h >> 13) & 7, cnt = (h >> 16) & 0x1FFF, op = h >> 29;
        switch (op) {
        case 1: for (uint32_t k = 0; k < cnt && i < nwords; k++) method(ch, sub, m + k, pb[i++]); break;      /* increasing */
        case 3: for (uint32_t k = 0; k < cnt && i < nwords; k++) method(ch, sub, m, pb[i++]); break;          /* non-increasing */
        case 4: method(ch, sub, m, cnt); break;                                                               /* immediate */
        case 5: for (uint32_t k = 0; k < cnt && i < nwords; k++) method(ch, sub, k ? m + 1 : m, pb[i++]); break; /* increment once */
        case 0: if (h == 0) break;          /* old-style increasing (count bits 16-28, like op 1) */
            { static volatile LONG w; if (InterlockedIncrement(&w) <= 5) klog("gpu: pushbuffer op 0 header %#x", h); }
            for (uint32_t k = 0; k < cnt && i < nwords; k++) method(ch, sub, m + k, pb[i++]); break;
        case 2:                              /* old-style non-increasing (like op 3) */
            { static volatile LONG w; if (InterlockedIncrement(&w) <= 5) klog("gpu: pushbuffer op 2 header %#x", h); }
            for (uint32_t k = 0; k < cnt && i < nwords; k++) method(ch, sub, m, pb[i++]); break;
        default: { static volatile LONG w; if (op != 7 && InterlockedIncrement(&w) <= 5) klog("gpu: pushbuffer op %u header %#x ends segment", op, h); }
            mme_flush(ch); return;    /* end of segment */
        }
        mme_flush(ch);      /* a macro runs once its call's last parameter has arrived */
    }
}

/* one submission: n GPFIFO entries {addr[39:0], length in words at bits 62:42} */
static void gpu_run(int channel_fd, const uint64_t *entries, uint32_t n) {
    if (channel_fd < 0 || channel_fd >= 256) return;
    vk_note_submit();                                   /* constant-buffer copies of earlier submits are compared again */
    static SRWLOCK create_lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&create_lock);
    if (!g_chan[channel_fd]) { Channel *c = calloc(1, sizeof(Channel)); InitializeCriticalSection(&c->lock); g_chan[channel_fd] = c; }
    ReleaseSRWLockExclusive(&create_lock);
    Channel *ch = g_chan[channel_fd];
    if (g_no_vk < 0) g_no_vk = getenv("SSBU_NO_VK") != NULL;
    if (g_query_pixels < 0) g_query_pixels = getenv("SSBU_QUERY_PIXELS") && atoi(getenv("SSBU_QUERY_PIXELS"));
    EnterCriticalSection(&ch->lock);
    ch->st_submits++; ch->st_entries += n;
    for (uint32_t k = 0; k < n; k++) {
        uint64_t e = entries[k];
        uint64_t va = e & 0xFFFFFFFFFCULL;
        uint32_t len = (uint32_t)((e >> 42) & 0x1FFFFF);
        uint64_t a = gpu_translate(va);
        InterlockedIncrement64(&g_stats_entries);
        if (!a || !len) { static volatile LONG w; if (InterlockedIncrement(&w) <= 5) klog("gpu: gpfifo entry %#llx -> unmapped (va %#llx len %u)", (unsigned long long)e, (unsigned long long)va, len); continue; }
        run_pushbuffer(ch, (uint32_t *)(g_mem + a), len);
    }
    LeaveCriticalSection(&ch->lock);
}

/* ---------------------------------------------------------------- GPU thread
 * Submissions and presents go through one ordered queue, run by a dedicated thread (as the console's GPU runs
 * beside the CPU). A submission's syncpoint advances only once its commands are processed, so the game's fence
 * waits are real waits. A present is ordered after the frame's commands, so a buffer is never redrawn before it
 * was shown. At most 2 presents may be pending (frame latency). SSBU_GPU_SYNC=1: old synchronous behaviour. */
typedef struct GpuJob { int fd; uint32_t n; uint64_t *e; volatile LONG *sp; uint32_t sp_val; void (*fn)(int); int arg; } GpuJob;
#define GQ 4096
static GpuJob g_q[GQ]; static uint32_t g_qh, g_qt;
static SRWLOCK g_ql = SRWLOCK_INIT;
static CONDITION_VARIABLE g_q_work = CONDITION_VARIABLE_INIT, g_q_done = CONDITION_VARIABLE_INIT;
static SRWLOCK g_spl = SRWLOCK_INIT; static CONDITION_VARIABLE g_sp_cv = CONDITION_VARIABLE_INIT;
static int g_pending_presents;
static int g_gpu_async = -1;

static void syncpt_set(volatile LONG *sp, uint32_t v) {
    AcquireSRWLockExclusive(&g_spl);
    if ((int32_t)(v - (uint32_t)*sp) > 0) InterlockedExchange(sp, (LONG)v);
    ReleaseSRWLockExclusive(&g_spl);
    WakeAllConditionVariable(&g_sp_cv);
}
/* block until the syncpoint reaches thr (wrap-aware); gives up after 5 s so a lost signal cannot hang the game */
void gpu_syncpt_wait(volatile LONG *sp, uint32_t thr) {
    if ((int32_t)((uint32_t)*sp - thr) >= 0) return;
    ULONGLONG until = GetTickCount64() + 5000;
    AcquireSRWLockExclusive(&g_spl);
    while ((int32_t)((uint32_t)*sp - thr) < 0) {
        if (GetTickCount64() > until) {
            static volatile LONG w; if (InterlockedIncrement(&w) <= 5) klog("gpu: syncpoint wait for %u timed out (at %u)", thr, (uint32_t)*sp);
            InterlockedExchange(sp, (LONG)thr); break;
        }
        SleepConditionVariableSRW(&g_sp_cv, &g_spl, 50, 0);
    }
    ReleaseSRWLockExclusive(&g_spl);
}

/* GPU thread time (QueryPerformanceCounter ticks), printed by vk.c's per-frame profile: idle (queue empty),
   command processing (gpu_run, which includes Vulkan draw recording) and presents */
volatile LONG64 g_gt_idle, g_gt_run, g_gt_present;
static inline int64_t gt_now(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static HANDLE g_gpu_thread_h;
static DWORD WINAPI gpu_thread(void *unused) {
    for (;;) {
        int64_t t0 = gt_now();
        AcquireSRWLockExclusive(&g_ql);
        while (g_qh == g_qt) SleepConditionVariableSRW(&g_q_work, &g_ql, INFINITE, 0);
        GpuJob j = g_q[g_qh % GQ];
        ReleaseSRWLockExclusive(&g_ql);
        int64_t t1 = gt_now(); g_gt_idle += t1 - t0;
        if (j.fn) { j.fn(j.arg); g_gt_present += gt_now() - t1; }
        else { gpu_run(j.fd, j.e, j.n); free(j.e); g_gt_run += gt_now() - t1; }
        if (j.sp) syncpt_set(j.sp, j.sp_val);
        AcquireSRWLockExclusive(&g_ql);
        g_qh++;
        if (j.fn) g_pending_presents--;
        ReleaseSRWLockExclusive(&g_ql);
        WakeAllConditionVariable(&g_q_done);
    }
    return 0;
}
static int gpu_async(void) {
    static SRWLOCK once = SRWLOCK_INIT;
    if (g_gpu_async < 0) {
        AcquireSRWLockExclusive(&once);
        if (g_gpu_async < 0) {
            const char *e = getenv("SSBU_GPU_SYNC");
            int a = !(e && *e == '1');
            if (a) { HANDLE h = CreateThread(NULL, 64 << 20, gpu_thread, NULL, 0, NULL); SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL); g_gpu_thread_h = h; }
            klog("gpu: %s command processing", a ? "threaded" : "synchronous");
            g_gpu_async = a;
        }
        ReleaseSRWLockExclusive(&once);
    }
    return g_gpu_async;
}
static void enqueue(GpuJob j) {
    AcquireSRWLockExclusive(&g_ql);
    while (g_qt - g_qh >= GQ || (j.fn && g_pending_presents >= 2)) SleepConditionVariableSRW(&g_q_done, &g_ql, INFINITE, 0);
    g_q[g_qt % GQ] = j; g_qt++;
    if (j.fn) g_pending_presents++;
    ReleaseSRWLockExclusive(&g_ql);
    WakeAllConditionVariable(&g_q_work);
}
/* the commands of a channel submission; sp/sp_val: syncpoint to advance once they are processed */
void gpu_submit(int channel_fd, const uint64_t *entries, uint32_t n, volatile LONG *sp, uint32_t sp_val) {
    if (!gpu_async()) { gpu_run(channel_fd, entries, n); if (sp) syncpt_set(sp, sp_val); return; }
    GpuJob j = {channel_fd, n, malloc(8ull * (n ? n : 1)), sp, sp_val, NULL, 0};
    if (n) memcpy(j.e, entries, 8ull * n);
    enqueue(j);
}
/* run fn(arg) on the GPU thread after everything submitted so far (frame presentation) */
void gpu_call_ordered(void (*fn)(int), int arg) {
    if (!gpu_async()) { fn(arg); return; }
    GpuJob j = {0}; j.fn = fn; j.arg = arg;
    enqueue(j);
}

void gpu_dump_stats(void) {
    klog("gpu: %lld gpfifo entries, %lld methods, %lld semaphore writes", (long long)g_stats_entries,
         (long long)g_stats_methods, (long long)g_stats_semaphores);
    if (!g_no_vk) vk_dump_stats();
    klog("gpu: %lld compute dispatches; address space: %d mappings (%lld maps, %lld unmaps, %lld remaps)", (long long)g_stats_compute,
         g_nmaps, (long long)g_stats_maps, (long long)g_stats_unmaps, (long long)g_stats_remaps);
    for (int f = 0; f < 256; f++) if (g_chan[f]) {
        Channel *c = g_chan[f]; char ob[300]; int k = 0;
        for (int i = 0; i < c->st_nobjs; i++) k += snprintf(ob + k, sizeof ob - k, " %u:%04x", c->st_objs[i] >> 16, c->st_objs[i] & 0xFFFF);
        klog("gpu: channel fd %d: %lld submits, %lld entries, methods host %lld 3D %lld compute %lld i2m %lld dma %lld 2D %lld; %lld compute launches, %lld dma launches; objects%s",
             f, (long long)c->st_submits, (long long)c->st_entries, (long long)c->st_meth[0], (long long)c->st_meth[1], (long long)c->st_meth[2],
             (long long)c->st_meth[3], (long long)c->st_meth[4], (long long)c->st_meth[5], (long long)c->st_launch, (long long)c->st_dma, ob);
    }
    { char rb[800]; int k = 0;
      for (int i = 0; i < 32; i++) if (g_stats_report[i][0] || g_stats_report[i][1])
          k += snprintf(rb + k, sizeof rb - k, " sel%d short %lld long %lld;", i, (long long)g_stats_report[i][0], (long long)g_stats_report[i][1]);
      klog("gpu: report semaphores:%s (SSBU_QUERY_PIXELS=%d)", rb, g_query_pixels); }
    for (int e = 0; e < 2; e++) for (int t0 = 0; t0 < 16; t0++) for (int t1 = 0; t1 < 16; t1++) if (g_stats_slot[e][t0][t1])
        klog("gpu: draws with slot0 %s type %d, slot1 type %d: %lld", e ? "ENABLED" : "disabled", t0, t1, (long long)g_stats_slot[e][t0][t1]);
    klog("gpu: dropped mappings: %lld table full, %lld handle without memory, %lld remaps outside a mapping; %d map records",
         (long long)g_stats_map_full, (long long)g_stats_map_noaddr, (long long)g_stats_remap_miss, g_nmaprec);
    klog("gpu: %lld macro calls executed, %lld draws, %d distinct shaders (%lld new files)", (long long)g_stats_macros,
         (long long)g_stats_draws, g_nknown, (long long)g_stats_new_shaders);
    klog("gpu: %lld colour clears executed, %lld skipped (unknown format / unmapped)", (long long)g_stats_clears,
         (long long)g_stats_clear_skipped);
    for (int s = 0; s < 6; s++) {
        int cnt = 0; char line[4000]; int n = 0;
        for (int w = 0; w < 0x1000 / 64; w++) for (int b = 0; b < 64; b++) if (g_unknown_methods[s][w] >> b & 1) {
            if (n < 3900) n += snprintf(line + n, sizeof line - n, "%x ", w * 64 + b);
            cnt++;
        }
        if (cnt) klog("gpu: %s: %d distinct methods not executed yet: %s%s", class_name(s), cnt, line, n >= 3900 ? "..." : "");
    }
}

/* ---------------------------------------------------------------- MAPDIFF (SSBU_CTL): which GPU-visible memory changes?
 * First call hashes every 4 KB page of every GPU mapping; the second compares and logs the changed ranges (GPU VA,
 * guest address, size) - finds buffers the CPU rewrites every frame (dynamic vertex data, constants...). */
typedef struct { uint64_t va, cpu; uint64_t h; } PageHash;
static PageHash *g_ph; static size_t g_nph;
static uint64_t page_hash(const uint8_t *p) {
    const uint64_t *q = (const uint64_t *)p; uint64_t h = 0x9E3779B97F4A7C15ULL;
    for (int i = 0; i < 512; i++) h = (h ^ q[i]) * 0x100000001B3ULL;
    return h;
}
void gpu_mapdiff(void) {
    AcquireSRWLockShared(&g_mlock);
    if (!g_ph) {
        size_t n = 0;
        for (int i = 0; i < g_nmaps; i++) n += g_maps[i].size >> 12;
        g_ph = malloc(n * sizeof *g_ph); g_nph = 0;
        for (int i = 0; i < g_nmaps; i++)
            for (uint64_t o = 0; o + 0x1000 <= g_maps[i].size; o += 0x1000) {
                uint64_t c = g_maps[i].cpu + o;
                g_ph[g_nph++] = (PageHash){g_maps[i].va + o, c, page_hash(g_mem + c)};
            }
        klog("mapdiff: %zu pages hashed (%llu MB)", g_nph, (unsigned long long)(g_nph >> 8));
    } else {
        int nr = 0; uint64_t rva = 0, rcpu = 0, rlen = 0, total = 0;
        for (size_t k = 0; k <= g_nph; k++) {
            int ch = k < g_nph && page_hash(g_mem + g_ph[k].cpu) != g_ph[k].h;
            if (ch && rlen && g_ph[k].va == rva + rlen && g_ph[k].cpu == rcpu + rlen) { rlen += 0x1000; continue; }
            if (rlen) { total += rlen; if (nr++ < 400) klog("mapdiff: changed va %#llx guest %#llx size %#llx", (unsigned long long)rva, (unsigned long long)rcpu, (unsigned long long)rlen); rlen = 0; }
            if (ch) { rva = g_ph[k].va; rcpu = g_ph[k].cpu; rlen = 0x1000; }
        }
        klog("mapdiff: %d changed ranges, %llu KB", nr, (unsigned long long)(total >> 10));
        free(g_ph); g_ph = NULL;
    }
    ReleaseSRWLockShared(&g_mlock);
}
/* reverse lookup: GPU VA mapping a guest address (0 if no GPU mapping covers it) */
uint64_t gpu_guest_to_va(uint64_t g) {
    uint64_t r = 0;
    AcquireSRWLockShared(&g_mlock);
    for (int i = 0; i < g_nmaps; i++) if (g >= g_maps[i].cpu && g < g_maps[i].cpu + g_maps[i].size) { r = g_maps[i].va + (g - g_maps[i].cpu); break; }
    ReleaseSRWLockShared(&g_mlock);
    return r;
}
