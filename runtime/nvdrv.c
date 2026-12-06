/* nvdrv.c - the nvdrv service (Nvidia kernel driver interface used by the NVN driver in the sdk).
 * We do not emulate the GPU: ioctls only need consistent driver-level answers (handles, ids, address-space
 * mappings, channel setup). Rendering itself is taken over at the NVN API level (nvn.c). */
#include <string.h>
#include "services.h"

#define DEF(var, nm, ...) static ServiceDef var = {nm, NULL, {__VA_ARGS__, {0, NULL}}}

enum { DEV_NONE, DEV_NVMAP, DEV_CTRL, DEV_CTRL_GPU, DEV_AS_GPU, DEV_GPU, DEV_NVDEC, DEV_VIC, DEV_NVJPG, DEV_DISPLAY };
static const char *k_devnames[] = {"?", "/dev/nvmap", "/dev/nvhost-ctrl", "/dev/nvhost-ctrl-gpu", "/dev/nvhost-as-gpu",
                                   "/dev/nvhost-gpu", "/dev/nvhost-nvdec", "/dev/nvhost-vic", "/dev/nvhost-nvjpg", "/dev/nvdisp-disp0"};
static int g_fd_dev[256];
static int g_next_fd = 1;

static uint32_t nv_open(Service *s, IpcReq *r) {
    char path[64] = {0};
    if (r->na) { uint64_t n = r->a[0].size < 63 ? r->a[0].size : 63; memcpy(path, g_mem + r->a[0].addr, n); }
    int dev = DEV_NONE;
    for (int i = 1; i < (int)(sizeof k_devnames / sizeof *k_devnames); i++) if (!strcmp(path, k_devnames[i])) dev = i;
    int fd = g_next_fd++;
    if (fd < 256) g_fd_dev[fd] = dev;
    klog("nvdrv: open(\"%s\") -> fd %d", path, fd);
    ROUT(uint32_t, 0, (uint32_t)fd); ROUT(uint32_t, 4, 0); return 0;
}

/* ---------------------------------------------------------------- per-device ioctl handlers */
typedef struct { uint8_t *in; uint8_t *out; uint32_t in_size, out_size; uint8_t *in2; uint32_t in2_size; uint32_t in1_size; } IoBuf;

void gpu_nvmap_create(uint32_t handle, uint32_t size);
void gpu_nvmap_alloc(uint32_t handle, uint64_t addr);
void gpu_as_map(uint64_t va, uint32_t handle, uint64_t offset, uint64_t size);
void gpu_as_remap(uint64_t base, uint64_t offset, uint64_t size);
void gpu_as_unmap(uint64_t va);
void gpu_submit(int channel_fd, const uint64_t *entries, uint32_t n, volatile LONG *sp, uint32_t sp_val);
void gpu_syncpt_wait(volatile LONG *sp, uint32_t thr);
uint32_t gpu_nvmap_size(uint32_t handle); uint64_t gpu_nvmap_addr(uint32_t handle);

static volatile LONG nvmap_next_handle = 1;
static int ioctl_nvmap(uint32_t nr, IoBuf *b) {
    switch (nr) {
    case 0x01: { /* CREATE {u32 size; u32 handle out} */
        uint32_t h = (uint32_t)InterlockedIncrement(&nvmap_next_handle) - 1;
        gpu_nvmap_create(h, *(uint32_t *)b->in);
        *(uint32_t *)(b->out + 4) = h; return 0; }
    case 0x03: /* FROM_ID {id; out handle} */
        *(uint32_t *)(b->out + 4) = *(uint32_t *)b->in; return 0;
    case 0x04: /* ALLOC {u32 handle, heap mask, flags, align; u8 kind, pad[7]; u64 addr} */
        gpu_nvmap_alloc(*(uint32_t *)b->in, *(uint64_t *)(b->in + 0x18)); return 0;
    case 0x05: /* FREE */
        return 0;
    case 0x09: { /* PARAM {handle, param; out value}: 1 size, 2 alignment, 3 base, 4 heap, 5 kind, 6 compression.
                  * 13.0.x nvn queries it right after ALLOC (v0 never did); answering 0 made nvnDeviceInitialize fail. */
        uint32_t h = *(uint32_t *)b->in, p = *(uint32_t *)(b->in + 4), v = 0;
        if (p == 1) v = gpu_nvmap_size(h);
        else if (p == 2) v = 0x1000;
        else if (p == 3) v = (uint32_t)gpu_nvmap_addr(h);
        else if (p == 4) v = 0x40000000;
        *(uint32_t *)(b->out + 8) = v;
        return 0; }
    case 0x0E: /* GET_ID {out id; handle} */
        *(uint32_t *)b->out = *(uint32_t *)(b->in + 4); return 0;
    }
    return -1;
}

static uint64_t as_next_va = 0x0000000400000000ULL;
static int ioctl_as_gpu(uint32_t nr, IoBuf *b) {
    switch (nr) {
    case 0x01: return 0;                                   /* BIND_CHANNEL */
    case 0x02: { /* ALLOC_SPACE {pages, page_size, flags, pad, offset} */
        uint32_t pages = *(uint32_t *)b->in, psz = *(uint32_t *)(b->in + 4), flags = *(uint32_t *)(b->in + 8);
        uint64_t size = (uint64_t)pages * psz, va;
        if (flags & 1) va = *(uint64_t *)(b->in + 16);   /* fixed */
        else { va = (as_next_va + psz - 1) & ~(uint64_t)(psz - 1); as_next_va = va + size; }
        *(uint64_t *)(b->out + 16) = va; return 0; }
    case 0x03: return 0;                                   /* FREE_SPACE */
    case 0x05: gpu_as_unmap(*(uint64_t *)b->in); return 0; /* UNMAP_BUFFER {offset} */
    case 0x06: { /* MAP_BUFFER_EX {flags, kind, nvmap handle, page_size, buffer_offset, mapping_size, offset} */
        uint32_t flags = *(uint32_t *)b->in, handle = *(uint32_t *)(b->in + 8);
        uint64_t offset = *(uint64_t *)(b->in + 16), size = *(uint64_t *)(b->in + 24), va;
        if (flags & 0x100) { gpu_as_remap(*(uint64_t *)(b->in + 32), offset, size); return 0; }   /* remap inside an existing mapping */
        uint64_t span = size ? size : (uint64_t)gpu_nvmap_size(handle) - offset;   /* 0 = the whole handle */
        if (flags & 1) va = *(uint64_t *)(b->in + 32);
        else { va = (as_next_va + 0x1FFFF) & ~0x1FFFFULL; as_next_va = va + (span ? span : 0x20000); }
        gpu_as_map(va, handle, offset, size);
        *(uint64_t *)(b->out + 32) = va; return 0; }
    case 0x08: { /* GET_VA_REGIONS */
        memset(b->out + 16, 0, 0x30);
        *(uint64_t *)(b->out + 16) = 0x04000000; *(uint32_t *)(b->out + 24) = 0x1000; *(uint64_t *)(b->out + 32) = 0x3FFBFFF;
        *(uint64_t *)(b->out + 40) = 0x0400000000ULL; *(uint32_t *)(b->out + 48) = 0x10000; *(uint64_t *)(b->out + 56) = 0x1BFFFF;
        return 0; }
    case 0x09: return 0;                                   /* INITIALIZE_EX */
    case 0x14: return 0;                                   /* REMAP */
    }
    return -1;
}

static int ioctl_ctrl_gpu(uint32_t nr, IoBuf *b) {
    switch (nr) {
    case 0x01: *(uint32_t *)b->out = 0x800; return 0;                   /* ZCULL_GET_CTX_SIZE */
    case 0x02: memset(b->out, 0, 0x28);                                 /* ZCULL_GET_INFO */
        *(uint32_t *)(b->out + 0) = 0x20; *(uint32_t *)(b->out + 4) = 0x20; *(uint32_t *)(b->out + 8) = 0x400;
        *(uint32_t *)(b->out + 12) = 0x1; *(uint32_t *)(b->out + 16) = 0x20; *(uint32_t *)(b->out + 20) = 0x10000; return 0;
    case 0x05: { /* GET_CHARACTERISTICS {u64 buf_size, u64 buf_addr, characteristics[0xA0]} - Tegra X1 values */
        uint8_t *g = b->out + 16; memset(g, 0, 0xA0);
        uint32_t *w = (uint32_t *)g;
        w[0] = 0x120;   /* arch GM200 */       w[1] = 0xB;     /* impl GM20B */   w[2] = 0xA1;  /* rev */
        w[3] = 1;       /* num_gpc */
        *(uint64_t *)(g + 0x10) = 0x40000;   /* L2 cache size */
        *(uint64_t *)(g + 0x18) = 0;         /* on-board video memory */
        w[8] = 2;       /* tpc per gpc */      w[9] = 0x20;    /* bus type AXI */
        w[10] = 0x20000;/* big page size */    w[11] = 0x20000;/* compression page size */
        w[12] = 0x1B;   /* pde coverage bits */w[13] = 0x30000;/* available big page sizes */
        w[14] = 1;      /* gpc mask */         w[15] = 0x503;  /* sm arch sm version */
        w[16] = 0x503;  /* sm arch spa version */ w[17] = 0x80; /* warp count */
        w[18] = 0x28;   /* gpu va bits */      w[19] = 0;
        *(uint64_t *)(g + 0x50) = 0x55;      /* flags */
        w[22] = 0x902D; /* 2D */               w[23] = 0xB197; /* 3D */           w[24] = 0xB1C0; /* compute */
        w[25] = 0xB06F; /* gpfifo */           w[26] = 0xA140; /* inline-to-mem */ w[27] = 0xB0B5; /* dma copy */
        w[28] = 1;      /* max fbps */         w[29] = 0;      /* fbp mask */
        w[30] = 2;      /* ltc per fbp */      w[31] = 1;      /* lts per ltc */
        w[32] = 0;      /* tex per tpc */      w[33] = 1;      /* max gpc */
        w[34] = 0x21D70;/* rop l2 mask 0 */    w[35] = 0;
        *(uint64_t *)(g + 0x90) = 0x6230326D67ULL;  /* "gm20b" */
        *(uint64_t *)(g + 0x98) = 0;
        *(uint64_t *)b->out = 0xA0; return 0; }
    case 0x06: {    /* GET_TPC_MASKS, args 0x18 bytes: +0 u32 mask_buf_size, +4 pad, +8 u64 mask_buf_addr, +0x10 u32 tpc_mask, +0x14 pad.
                     * nvrm (sdk f_f162890) sends mask_buf_size = num_gpc * 4 and copies the mask from +0x10 (one u32 per GPC,
                     * bit i = TPC i present). The input fields are kept; only +0x10..+0x17 is answered.
                     * Mask = all TPCs of the single GPC declared by GET_CHARACTERISTICS above (num_gpc 1, tpc/gpc 2) = 0b11. */
        uint32_t bufsz = *(uint32_t *)b->out, mask = bufsz ? (1u << 2) - 1 : 0;
        *(uint32_t *)(b->out + 0x10) = mask; *(uint32_t *)(b->out + 0x14) = 0;
        static volatile LONG once; if (InterlockedIncrement(&once) <= 4) klog("nvdrv: GET_TPC_MASKS mask_buf_size %u buf %#llx -> tpc_mask %#x",
            bufsz, (unsigned long long)*(uint64_t *)(b->out + 8), mask);
        return 0; }
    case 0x14: *(uint32_t *)b->out = 0; return 0;                       /* GET_ACTIVE_SLOT_MASK */
    case 0x1C: *(uint64_t *)b->out = ticks_now() * 52ULL; return 0;     /* GET_GPU_TIME (ns) */
    }
    return -1;
}

static volatile LONG g_syncpt_next = 20;
static volatile LONG g_syncpt[256];        /* host-side syncpoint counters: work completed */
static volatile LONG g_syncpt_max[256];    /* values handed out to submissions (completed <= max) */
static uint32_t g_fd_syncpt[256];          /* channel fd -> its syncpoint */
/* nvhost-gpu (channel) ioctls: channel setup only needs to succeed; ALLOC_GPFIFO_EX2 hands back a fence */
static int ioctl_gpu(uint32_t nr, IoBuf *b, uint32_t fd) {
    switch (nr) {
    case 0x01: /* SET_NVMAP_FD */           case 0x03: /* SET_CLIENT_DATA */
    case 0x09: /* ALLOC_OBJ_CTX */          case 0x0B: /* ZCULL_BIND */
    case 0x0C: /* SET_ERROR_NOTIFIER */     case 0x0D: /* SET_PRIORITY */
    case 0x12: /* SET_TIMESLICE */          case 0x1D: /* SET_USER_DATA */
        return 0;
    case 0x08:   /* SUBMIT_GPFIFO {u64 gpfifo, u32 entries, u32 flags, fence {u32 id, u32 value}} */
    case 0x1B: { /* KICKOFF_PB: same layout */
        /* the GPU thread processes the work; the returned fence is reached once it is done */
        uint32_t id = fd < 256 ? g_fd_syncpt[fd] : 20;
        uint32_t flags = *(uint32_t *)(b->in + 0x0C), nent = *(uint32_t *)(b->in + 8);
        uint32_t v = (uint32_t)InterlockedIncrement(&g_syncpt_max[id]);
        /* GPFIFO entries: KICKOFF_PB passes them in the second input buffer, SUBMIT_GPFIFO right after the args */
        if (nr == 0x1B && b->in2 && b->in2_size >= 8ULL * nent) gpu_submit((int)fd, (const uint64_t *)b->in2, nent, &g_syncpt[id], v);
        else if (nr == 0x08 && b->in1_size >= 0x18 + 8ULL * nent) gpu_submit((int)fd, (const uint64_t *)(b->in + 0x18), nent, &g_syncpt[id], v);
        else gpu_submit((int)fd, NULL, 0, &g_syncpt[id], v);
        *(uint32_t *)(b->out + 0x10) = id; *(uint32_t *)(b->out + 0x14) = v;
        static volatile LONG logged; if (InterlockedIncrement(&logged) <= 8)
            klog("nvdrv: submit on fd %u (%u entries, flags %#x) -> fence {%u, %u}", fd, *(uint32_t *)(b->in + 8), flags, id, v);
        return 0; }
    case 0x1A: { /* ALLOC_GPFIFO_EX2 {num entries, flags, unk[5]; fence out {id, value}} */
        uint32_t id = (uint32_t)InterlockedIncrement(&g_syncpt_next) - 1;
        if (fd < 256) g_fd_syncpt[fd] = id;
        *(uint32_t *)(b->out + 0x0C) = id; *(uint32_t *)(b->out + 0x10) = (uint32_t)g_syncpt[id];
        klog("nvdrv: channel fd %u uses syncpoint %u", fd, id);
        return 0; }
    }
    return -1;
}

/* ---------------------------------------------------------------- nvhost-nvdec / nvhost-vic (host1x channels)
 * MAP_BUFFER pins nvmap handles at 32-bit device addresses (IOVA) that the command streams use; SUBMIT hands
 * command buffers (host1x opcodes) to host1x.c, which runs them at once, then the fences are reached. */
uint64_t gpu_nvmap_addr(uint32_t handle);
uint32_t host1x_pin(uint32_t handle, uint64_t cpu, uint32_t size);
void host1x_unpin(uint32_t handle);
void host1x_run(int dev_vic, const uint32_t *words, uint32_t n);
static uint32_t g_h1x_syncpt[2];
static int ioctl_host1x(int dev, uint32_t nr, uint32_t type, IoBuf *b, uint32_t fd) {
    int vic = dev == DEV_VIC;
    if (type == 'H') return 0;                                       /* SET_NVMAP_FD */
    { static volatile LONG nl; if (InterlockedIncrement(&nl) <= 30) {
        char t[400]; int k = 0; const uint32_t *w = (const uint32_t *)b->in;
        for (uint32_t i = 0; i < b->in1_size / 4 && i < 24; i++) k += snprintf(t + k, sizeof t - k, " %x", w[i]);
        klog("host1x: %s ioctl nr %#x in (%u bytes):%s", vic ? "vic" : "nvdec", nr, b->in1_size, t); } }
    if (!g_h1x_syncpt[vic]) { g_h1x_syncpt[vic] = (uint32_t)InterlockedIncrement(&g_syncpt_next) - 1;
                              klog("host1x: %s uses syncpoint %u", vic ? "vic" : "nvdec", g_h1x_syncpt[vic]); }
    switch (nr) {
    case 0x01: { /* SUBMIT {cmdbuf count, reloc count, syncpt incr count, fence count} + arrays */
        const uint32_t *w = (const uint32_t *)b->in; uint32_t ncb = w[0], nrel = w[1], ninc = w[2], nfence = w[3];
        uint32_t off = 16;
        const uint32_t *cbs = (const uint32_t *)(b->in + off); off += ncb * 12;
        off += nrel * 16 + nrel * 4;                                   /* relocations + shifts (addresses are IOVAs already) */
        const uint32_t *inc = (const uint32_t *)(b->in + off); off += ninc * 20;
        uint32_t fence_off = off; off += nfence * 4;         /* fences: u32 thresholds */
        if (off > b->in1_size) { klog("host1x: submit larger than its buffer (%u > %u)", off, b->in1_size); return 0; }
        for (uint32_t i = 0; i < ncb; i++) {
            uint64_t a = gpu_nvmap_addr(cbs[i * 3]);
            if (a) host1x_run(vic, (const uint32_t *)(g_mem + a + cbs[i * 3 + 1]), (uint32_t)cbs[i * 3 + 2]);
        }
        /* every increment the work promised has happened: fences = new values */
        uint32_t *fo = (uint32_t *)(b->out + fence_off);
        for (uint32_t i = 0; i < ninc; i++) {
            uint32_t id = inc[i * 5] & 0xFF, n = inc[i * 5 + 1];
            LONG v = InterlockedAdd(&g_syncpt_max[id], (LONG)n); InterlockedExchange(&g_syncpt[id], v);
            if (i < nfence) fo[i] = (uint32_t)v;
        }
        b->out_size = off;
        return 0; }
    case 0x02: /* GET_SYNCPOINT {param, value out} */
        *(uint32_t *)(b->out + 4) = g_h1x_syncpt[vic]; return 0;
    case 0x03: /* GET_WAITBASE */
        *(uint32_t *)(b->out + 4) = 0; return 0;
    case 0x07: case 0x08: return 0;                                  /* SET_SUBMIT_TIMEOUT / SET_NVMAP_FD */
    case 0x09: { /* MAP_BUFFER {count, reserved, attach}, {handle, address out}[] */
        uint32_t n = *(uint32_t *)b->in;
        for (uint32_t i = 0; i < n && 12 + i * 8 + 8 <= b->in1_size; i++) {
            uint32_t h = *(uint32_t *)(b->in + 12 + i * 8);
            *(uint32_t *)(b->out + 12 + i * 8 + 4) = host1x_pin(h, gpu_nvmap_addr(h), gpu_nvmap_size(h));
        }
        b->out_size = 12 + n * 8; return 0; }
    case 0x0A: { /* UNMAP_BUFFER */
        uint32_t n = *(uint32_t *)b->in;
        for (uint32_t i = 0; i < n && 12 + i * 8 + 8 <= b->in1_size; i++) host1x_unpin(*(uint32_t *)(b->in + 12 + i * 8));
        return 0; }
    }
    (void)fd;
    return -1;
}

static int ioctl_ctrl(uint32_t nr, IoBuf *b) {
    switch (nr) {
    case 0x14: { /* SYNCPT_READ {u32 id, u32 value out} */
        uint32_t id = *(uint32_t *)b->in & 0xFF; *(uint32_t *)(b->out + 4) = (uint32_t)g_syncpt[id]; return 0; }
    case 0x15: { uint32_t id = *(uint32_t *)b->in & 0xFF; InterlockedIncrement(&g_syncpt_max[id]); InterlockedIncrement(&g_syncpt[id]); return 0; }   /* SYNCPT_INCR */
    case 0x16: case 0x19: { /* SYNCPT_WAIT(EX) {u32 id, u32 threshold, s32 timeout, u32 value out} */
        uint32_t id = *(uint32_t *)b->in & 0xFF, thr = *(uint32_t *)(b->in + 4);
        if ((int32_t)(thr - (uint32_t)g_syncpt_max[id]) <= 0) gpu_syncpt_wait(&g_syncpt[id], thr);   /* submitted work: wait for it */
        else { g_syncpt_max[id] = thr; g_syncpt[id] = thr; }                                          /* nothing will reach it */
        *(uint32_t *)(b->out + 12) = (uint32_t)g_syncpt[id]; return 0; }
    case 0x1E: case 0x1F: { /* EVENT_WAIT(_ASYNC) {u32 syncpt id, u32 threshold, s32 timeout, u32 value out} */
        uint32_t id = *(uint32_t *)b->in & 0xFF, thr = *(uint32_t *)(b->in + 4);
        /* a threshold of submitted work: wait for the GPU thread. Beyond anything submitted (the driver also
         * waits for thresholds like 0xFFFFFFFF): satisfied at once, as before */
        if ((int32_t)(thr - (uint32_t)g_syncpt_max[id]) <= 0) gpu_syncpt_wait(&g_syncpt[id], thr);
        else if (thr > (uint32_t)g_syncpt[id]) { g_syncpt_max[id] = (LONG)thr; g_syncpt[id] = (LONG)thr; }
        *(uint32_t *)(b->out + 12) = (uint32_t)g_syncpt[id];
        static volatile LONG logged; if (InterlockedIncrement(&logged) <= 8)
            klog("nvdrv: EVENT_WAIT in %08x %08x %08x %08x -> value %u",
                 ((uint32_t *)b->in)[0], ((uint32_t *)b->in)[1], ((uint32_t *)b->in)[2], ((uint32_t *)b->in)[3], (uint32_t)g_syncpt[id]);
        return 0; }
    case 0x1B: { /* GET_CONFIG */ memset(b->out + 0x41, 0, 0x41); return 0; }
    case 0x1D: case 0x20: case 0x21: case 0x22: return 0; /* EVENT_SIGNAL / REGISTER / UNREGISTER / KILL */
    }
    return -1;
}

static uint32_t nv_ioctl(Service *s, IpcReq *r) {
    uint32_t fd = RIN(uint32_t, 0), cmd = RIN(uint32_t, 4);
    uint32_t dir = cmd >> 30, size = (cmd >> 16) & 0x3FFF, type = (cmd >> 8) & 0xFF, nr = cmd & 0xFF;
    IoBuf b = {0};
    uint8_t inbuf[0x4000], outbuf[0x4000];   /* per call: ioctls arrive from many threads at once */
    memset(inbuf, 0, sizeof inbuf); memset(outbuf, 0, sizeof outbuf);
    /* auto-select buffers: A/B when they have a size, otherwise the X (in) / C (out) pointer buffers */
    IpcBuf *ib = (r->na && r->a[0].size) ? &r->a[0] : (r->nx ? &r->x[0] : NULL);
    IpcBuf *ob = (r->nb && r->b[0].size) ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    if (ib) memcpy(inbuf, g_mem + ib->addr, ib->size < sizeof inbuf ? ib->size : sizeof inbuf);
    memcpy(outbuf, inbuf, ib && ib->size > size ? (ib->size < sizeof inbuf ? ib->size : sizeof inbuf) : size);    /* in/out structs: start from the input */
    b.in = inbuf; b.out = outbuf; b.in_size = size; b.out_size = size;
    b.in1_size = ib ? (uint32_t)(ib->size < sizeof inbuf ? ib->size : sizeof inbuf) : 0;
    /* Ioctl2/3 carry a second input buffer (e.g. the GPFIFO entries of KICKOFF_PB) */
    IpcBuf *ib2 = (r->na > 1 && r->a[1].size) ? &r->a[1] : (r->nx > 1 && r->x[1].size ? &r->x[1] : NULL);
    if (ib2) { b.in2 = g_mem + ib2->addr; b.in2_size = (uint32_t)ib2->size; }
    int dev = fd < 256 ? g_fd_dev[fd] : DEV_NONE;
    if (dev == DEV_CTRL && nr == 0x1E) {
        static volatile LONG dbg; if (InterlockedIncrement(&dbg) <= 3) {
            for (int i = 0; i < r->na; i++) klog("  ewait A%d addr %#llx size %#llx", i, (unsigned long long)r->a[i].addr, (unsigned long long)r->a[i].size);
            for (int i = 0; i < r->nx; i++) klog("  ewait X%d addr %#llx size %#llx", i, (unsigned long long)r->x[i].addr, (unsigned long long)r->x[i].size);
            for (int i = 0; i < r->nb; i++) klog("  ewait B%d addr %#llx size %#llx", i, (unsigned long long)r->b[i].addr, (unsigned long long)r->b[i].size);
            for (int i = 0; i < r->nc; i++) klog("  ewait C%d addr %#llx size %#llx", i, (unsigned long long)r->c[i].addr, (unsigned long long)r->c[i].size);
            klog("  ewait raw in: fd %u cmd %08x in_size %u", fd, cmd, r->in_size);
        }
    }
    static volatile LONG g_ioctl_logged; static int g_ioctl_verbose = -1;   /* each ioctl: first 200 only (SSBU_VERBOSE=1: all) */
    if (g_ioctl_verbose < 0) { const char *e = getenv("SSBU_VERBOSE"); g_ioctl_verbose = e && *e == '1'; }
    int rc = -1;
    switch (dev) {
    case DEV_NVMAP: rc = ioctl_nvmap(nr, &b); break;
    case DEV_AS_GPU: rc = ioctl_as_gpu(nr, &b); break;
    case DEV_CTRL_GPU: rc = ioctl_ctrl_gpu(nr, &b); break;
    case DEV_GPU: rc = ioctl_gpu(nr, &b, fd); break;
    case DEV_CTRL: rc = ioctl_ctrl(nr, &b); break;
    case DEV_NVDEC: case DEV_VIC: rc = ioctl_host1x(dev, nr, type, &b, fd); break;
    default: rc = 0;
    }
    if (rc) klog("nvdrv: UNHANDLED ioctl %s nr %#x (type %#x dir %u size %#x) -> ok, echo input", k_devnames[dev], nr, type, dir, size);
    else if (InterlockedIncrement(&g_ioctl_logged) <= 200 || g_ioctl_verbose) klog("nvdrv: ioctl %s nr %#x size %#x (bufs: %dA %dB %dX %dC, A0 size %#llx, B0 size %#llx)", k_devnames[dev], nr, size,
              r->na, r->nb, r->nx, r->nc, r->na ? (unsigned long long)r->a[0].size : 0ULL, r->nb ? (unsigned long long)r->b[0].size : 0ULL);
    if (dir & 2) {  /* read direction: copy back to the B / C buffer */
        uint32_t n = b.out_size > size ? b.out_size : size;     /* some ioctls return arrays past the struct */
        if (ob) memcpy(g_mem + ob->addr, outbuf, ob->size < n ? ob->size : n);
    }
    if (r->cmd == 12) {  /* Ioctl3: extra output buffer gets the inline payload (13.0.x sdk) */
        IpcBuf *ob2 = (r->nb > 1 && r->b[1].size) ? &r->b[1] : (r->nc > 1 && r->c[1].size ? &r->c[1] : NULL);
        const uint8_t *src = NULL; uint32_t n2 = 0;
        if (dev == DEV_CTRL_GPU && nr == 0x05) { src = outbuf + 16; n2 = 0xA0; }        /* GET_CHARACTERISTICS */
        else if (dev == DEV_CTRL_GPU && nr == 0x06) { src = outbuf + 0x10; n2 = 4; }    /* GET_TPC_MASKS */
        else if (dev == DEV_AS_GPU && nr == 0x08) { src = outbuf + 16; n2 = 0x30; }     /* GET_VA_REGIONS: 2 regions */
        if (ob2 && src) memcpy(g_mem + ob2->addr, src, ob2->size < n2 ? ob2->size : n2);
    }
    ROUT(uint32_t, 0, 0); return 0;
}
static uint32_t nv_close(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
static uint32_t nv_initialize(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
static uint32_t nv_query_event(Service *s, IpcReq *r) {
    uint32_t h = event_create("nvdrv event", 0); out_copy(r, h); ROUT(uint32_t, 0, 0); return 0; }
static uint32_t nv_set_aruid(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
static uint32_t nv_ok(Service *s, IpcReq *r) { return 0; }
DEF(nvdrv_def, "nvdrv", {0, nv_open}, {1, nv_ioctl}, {2, nv_close}, {3, nv_initialize}, {4, nv_query_event},
    {8, nv_set_aruid}, {11, nv_ioctl}, {12, nv_ioctl}, {13, nv_ok});
static ServiceDef nvdrv_a_def, nvdrv_s_def;

void nvdrv_register(void) {
    nvdrv_a_def = nvdrv_def; nvdrv_a_def.name = "nvdrv:a";
    nvdrv_s_def = nvdrv_def; nvdrv_s_def.name = "nvdrv:s";
    service_register(&nvdrv_def); service_register(&nvdrv_a_def); service_register(&nvdrv_s_def);
}
