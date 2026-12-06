/* vp9.c - VP9 video decoding for the NVDEC engine (host1x.c).
 *
 * The game parses the VP9 headers itself and hands NVDEC the tile data of a frame, a "picture info" block and
 * the probability tables to use. We rebuild a complete VP9 frame from that (uncompressed header + boolean-coded
 * compressed header that moves the decoder's probability context to the game's tables + the tile data) and
 * decode it with libavcodec (FFmpeg DLLs in tools/third_party/ffmpeg, loaded at run time, LGPL).
 * Prototype and checker: tools/vp9/compose.py, tools/vp9/check.py.
 *
 * Picture info (NVDEC VP9 layout): 0x30 bitstream size, 0x60 width/height (u16), 0x68 flags (bit0 key frame,
 * bit3 error resilient, bit4 last frame shown, bit5 intra only), 0x6C ref sign bias[4], 0x70 filter level,
 * 0x71 sharpness, 0x72 base q, 0x73 y dc / 0x74 uv ac / 0x75 uv dc deltas, 0x77 tx mode, 0x78 high precision
 * mv, 0x79 interp filter, 0x7A reference mode, 0x7E/0x7F log2 tile cols/rows, 0x80 segmentation, 0xE4 loop
 * filter deltas. Entropy buffer: see tools/vp9/gen_defaults.py. */
#include <string.h>
#include <stdlib.h>
#include "kernel.h"
#include "vp9_defaults.h"
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/channel_layout.h>

#define NPROB 0xEA0                        /* entropy buffer bytes used (coefficients end at 0x5A0 + 2304) */

/* ---------------------------------------------------------------- libavcodec (loaded at run time) */
static __typeof__(avcodec_find_decoder) *p_find_decoder;
static __typeof__(avcodec_alloc_context3) *p_alloc_context;
static __typeof__(avcodec_open2) *p_open;
static __typeof__(avcodec_send_packet) *p_send;
static __typeof__(avcodec_receive_frame) *p_receive;
static __typeof__(av_packet_alloc) *p_packet_alloc;
static __typeof__(av_frame_alloc) *p_frame_alloc;
static __typeof__(av_frame_unref) *p_frame_unref;
static __typeof__(avcodec_flush_buffers) *p_flush;
static __typeof__(av_channel_layout_default) *p_layout_default;
static AVCodecContext *g_dec; static AVPacket *g_pkt; static AVFrame *g_frm;
static int g_av_state;                     /* 0 not tried, 1 ready, -1 unavailable */

static int av_load(void) {
    if (g_av_state) return g_av_state > 0;
    g_av_state = -1;
    char exe[MAX_PATH], dir[MAX_PATH + 64];
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *sl = strrchr(exe, '\\'); if (sl) *sl = 0;
    snprintf(dir, sizeof dir, "%s\\..\\..\\tools\\third_party\\ffmpeg\\bin", exe);
    SetDllDirectoryA(dir);
    HMODULE ac = LoadLibraryA("avcodec-62.dll"), au = LoadLibraryA("avutil-60.dll");
    SetDllDirectoryA(NULL);
    if (!ac || !au) { klog("vp9: FFmpeg DLLs not found in %s: no video", dir); return 0; }
#define L(m, p, n) p = (__typeof__(p))(void *)GetProcAddress(m, n); if (!p) { klog("vp9: %s missing", n); return 0; }
    L(ac, p_find_decoder, "avcodec_find_decoder") L(ac, p_alloc_context, "avcodec_alloc_context3") L(ac, p_open, "avcodec_open2")
    L(ac, p_send, "avcodec_send_packet") L(ac, p_receive, "avcodec_receive_frame") L(ac, p_packet_alloc, "av_packet_alloc")
    L(au, p_frame_alloc, "av_frame_alloc") L(au, p_frame_unref, "av_frame_unref")
    L(ac, p_flush, "avcodec_flush_buffers") L(au, p_layout_default, "av_channel_layout_default")
#undef L
    const AVCodec *c = p_find_decoder(AV_CODEC_ID_VP9);
    if (!c) { klog("vp9: no VP9 decoder in avcodec"); return 0; }
    g_dec = p_alloc_context(c);
    g_dec->thread_count = 1;               /* one frame out per frame in, no delay */
    if (p_open(g_dec, c, NULL) < 0) { klog("vp9: cannot open the decoder"); return 0; }
    g_pkt = p_packet_alloc(); g_frm = p_frame_alloc();
    klog("vp9: decoder ready (libavcodec)");
    g_av_state = 1;
    return 1;
}

/* ---------------------------------------------------------------- probability update coding */
static uint8_t g_inv_map[255];
static int inv_recenter(int v, int m) { if (v > 2 * m) return v; return (v & 1) ? m - ((v + 1) >> 1) : m + (v >> 1); }
static int update_value(int d, int p) { return p <= 128 ? 1 + inv_recenter(g_inv_map[d], p - 1) : 255 - inv_recenter(g_inv_map[d], 255 - p); }
static uint8_t g_code[256][256];           /* (old, new) -> cheapest update code + 1 (0 = not computed) */
static int code_for(int old, int nw) {
    if (!g_code[old][nw]) {
        int d; for (d = 0; d < 254; d++) if (update_value(d, old) == nw) break;
        g_code[old][nw] = (uint8_t)(d + 1);
    }
    return g_code[old][nw] - 1;
}
static void init_tables(void) {
    static int done; if (done) return; done = 1;
    int n = 0;
    for (int i = 0; i < 20; i++) g_inv_map[n++] = (uint8_t)(7 + 13 * i);
    for (int v = 1; v < 254; v++) if ((v - 7) % 13 || v < 7) g_inv_map[n++] = (uint8_t)v;
    g_inv_map[n++] = 253;
}

/* ---------------------------------------------------------------- bit writers */
typedef struct { uint8_t *b; uint32_t nbits, cap; } BitW;
static void bw_put(BitW *w, uint32_t v, int n) {
    for (int i = n - 1; i >= 0; i--) {
        if ((w->nbits >> 3) >= w->cap) return;
        if ((v >> i) & 1) w->b[w->nbits >> 3] |= (uint8_t)(0x80 >> (w->nbits & 7));
        w->nbits++;
    }
}
static void bw_sbits(BitW *w, int v, int n) { bw_put(w, (uint32_t)(v < 0 ? -v : v), n); bw_put(w, v < 0, 1); }

typedef struct { uint32_t low, range; int count; uint8_t *buf; uint32_t pos, cap; } BoolW;   /* libvpx vpx_writer */
static void bool_write(BoolW *b, int bit, int prob) {
    uint32_t split = 1 + (((b->range - 1) * (uint32_t)prob) >> 8), range = split, low = b->low;
    if (bit) { low += split; range = b->range - split; }
    int shift = 0; while ((range << shift) < 128) shift++;
    range <<= shift;
    b->count += shift;
    if (b->count >= 0) {
        int offset = shift - b->count;
        if ((low << (offset - 1)) & 0x80000000u) {
            int x = (int)b->pos - 1;
            while (x >= 0 && b->buf[x] == 0xFF) { b->buf[x] = 0; x--; }
            if (x >= 0) b->buf[x]++;
        }
        if (b->pos < b->cap) b->buf[b->pos++] = (uint8_t)(low >> (24 - offset));
        low = (low << offset) & 0xFFFFFF;
        shift = b->count;
        b->count -= 8;
    }
    b->low = low << shift; b->range = range;
}
static void bool_lit(BoolW *b, uint32_t v, int n) { for (int i = n - 1; i >= 0; i--) bool_write(b, (v >> i) & 1, 128); }
static uint32_t bool_finish(BoolW *b) {
    for (int i = 0; i < 32; i++) bool_write(b, 0, 128);
    if (b->pos && (b->buf[b->pos - 1] & 0xE0) == 0xC0 && b->pos < b->cap) b->buf[b->pos++] = 0;
    return b->pos;
}

/* ---------------------------------------------------------------- the decoder state we mirror */
static uint8_t g_ctxs[4][NPROB];           /* the decoder's 4 saved probability contexts */
static uint8_t g_ctx[NPROB];               /* context being built for the current frame */
static uint32_t g_slots[8];                /* surface (IOVA >> 8) each reference slot holds */
static int g_lru[8] = {0, 1, 2, 3, 4, 5, 6, 7};

static void upd(BoolW *b, int o, int nw) {
    int old = g_ctx[o];
    if (nw == old || nw == 0) { bool_write(b, 0, 252); return; }
    bool_write(b, 1, 252);
    int d = code_for(old, nw);
    if (d < 16) { bool_write(b, 0, 128); bool_lit(b, d, 4); }
    else if (d < 32) { bool_write(b, 1, 128); bool_write(b, 0, 128); bool_lit(b, d - 16, 4); }
    else if (d < 64) { bool_write(b, 1, 128); bool_write(b, 1, 128); bool_write(b, 0, 128); bool_lit(b, d - 32, 5); }
    else {
        bool_write(b, 1, 128); bool_write(b, 1, 128); bool_write(b, 1, 128);
        int e = d - 64;
        if (e < 65) bool_lit(b, e, 7);
        else { int x = e + 65; bool_lit(b, x >> 1, 7); bool_write(b, x & 1, 128); }
    }
    g_ctx[o] = (uint8_t)nw;
}
static void upd_mv(BoolW *b, int o, int nw) {
    if (nw == g_ctx[o]) { bool_write(b, 0, 252); return; }
    bool_write(b, 1, 252); bool_lit(b, nw >> 1, 7);
    g_ctx[o] = (uint8_t)((nw >> 1) << 1 | 1);
}
static int slot_of(uint32_t s) { for (int i = 0; i < 8; i++) if (g_slots[i] == s) return i; return -1; }
static void lru_touch(int s) {
    int k = 0; for (int i = 0; i < 8; i++) if (g_lru[i] != s) g_lru[k++] = g_lru[i];
    g_lru[7] = s;
}

/* builds the complete frame into out (capacity cap); returns its size */
static uint32_t compose(const uint32_t *regs, const uint8_t *pi, const uint8_t *probs, const uint8_t *tiles, uint32_t ntiles,
                        int show, uint8_t *out, uint32_t cap) {
    init_tables();
    uint32_t flags; memcpy(&flags, pi + 0x68, 4);
    int key = flags & 1, errres = (flags >> 3) & 1, intra_only = (flags >> 5) & 1;
    uint16_t w, h; memcpy(&w, pi + 0x60, 2); memcpy(&h, pi + 0x62, 2);
    const int8_t *sbias = (const int8_t *)(pi + 0x6C);
    int level = pi[0x70], sharp = pi[0x71], base_q = pi[0x72];
    int ydc = (int8_t)pi[0x73], uvac = (int8_t)pi[0x74], uvdc = (int8_t)pi[0x75];
    int tx_mode = pi[0x77], hp = pi[0x78] & 1, interp = pi[0x79], ref_mode = pi[0x7A];
    int tcols = pi[0x7E], trows = pi[0x7F], lf_en = pi[0xE4] & 1;
    uint32_t outs = regs[0x10F], refs[3] = {regs[0x10C], regs[0x10D], regs[0x10E]};
    if (pi[0x80]) { static int w1; if (!w1++) klog("vp9: segmentation not supported yet (frame decoded without it)"); }
    if (!show) {} else intra_only = 0;
    if (key || errres) for (int c = 0; c < 4; c++) memcpy(g_ctxs[c], k_vp9_defaults, NPROB);
    /* frame context: the one from which the game's tables are reachable (motion vector probabilities only move
       to odd values) with the fewest updates */
    int ctx_idx = 0;
    if (!key && !intra_only) {
        int best = -1;
        for (int c = 0; c < 4; c++) {
            int cost = 0;
            for (int o = 0x400; o < NPROB; o++) if (g_ctxs[c][o] != probs[o]) cost += (o >= 0x53B && o < 0x580 && !(probs[o] & 1)) ? 100001 : 1;
            if (best < 0 || cost < best) { best = cost; ctx_idx = c; }
        }
    }
    memcpy(g_ctx, g_ctxs[ctx_idx], NPROB);
    /* reference slots: a surface keeps a slot; the frame refreshes the slot of its output surface */
    int ref_idx[3] = {0, 0, 0}, refresh = 0xFF;
    if (key) { for (int i = 0; i < 8; i++) g_slots[i] = outs; }
    else {
        for (int i = 0; i < 3; i++) { int s = slot_of(refs[i]); ref_idx[i] = s < 0 ? 0 : s; }
        int dst = slot_of(outs);
        if (dst < 0 || dst == ref_idx[0] || dst == ref_idx[1] || dst == ref_idx[2])
            for (int k = 0; k < 8; k++) { int s = g_lru[k]; if (s != ref_idx[0] && s != ref_idx[1] && s != ref_idx[2]) { dst = s; break; } }
        refresh = 1 << dst;
        for (int i = 0; i < 8; i++) if (i != dst && g_slots[i] == outs) g_slots[i] = 0;
        g_slots[dst] = outs;
        lru_touch(dst); for (int i = 0; i < 3; i++) lru_touch(ref_idx[i]);
    }
    /* ---- uncompressed header */
    uint8_t hdr[64]; memset(hdr, 0, sizeof hdr);
    BitW u = {hdr, 0, sizeof hdr};
    bw_put(&u, 2, 2); bw_put(&u, 0, 2); bw_put(&u, 0, 1);
    bw_put(&u, !key, 1); bw_put(&u, show, 1); bw_put(&u, errres, 1);
    if (key) { bw_put(&u, 0x498342, 24); bw_put(&u, 2, 3); bw_put(&u, 0, 1); bw_put(&u, w - 1, 16); bw_put(&u, h - 1, 16); bw_put(&u, 0, 1); }
    else {
        if (!show) bw_put(&u, intra_only, 1);
        if (!errres) bw_put(&u, 0, 2);
        if (intra_only) { bw_put(&u, 0x498342, 24); bw_put(&u, refresh, 8); bw_put(&u, w - 1, 16); bw_put(&u, h - 1, 16); bw_put(&u, 0, 1); }
        else {
            bw_put(&u, refresh, 8);
            for (int i = 0; i < 3; i++) { bw_put(&u, ref_idx[i], 3); bw_put(&u, sbias[1 + i] != 0, 1); }
            bw_put(&u, 0, 3); bw_put(&u, w - 1, 16); bw_put(&u, h - 1, 16); bw_put(&u, 0, 1);
            bw_put(&u, hp, 1);
            if (interp == 4) bw_put(&u, 1, 1);
            else { static const int lit[4] = {1, 0, 2, 3}; bw_put(&u, 0, 1); bw_put(&u, lit[interp & 3], 2); }
        }
    }
    if (!errres) { bw_put(&u, 1, 1); bw_put(&u, 1, 1); }          /* refresh context, parallel decoding mode */
    bw_put(&u, ctx_idx, 2);
    bw_put(&u, level, 6); bw_put(&u, sharp, 3); bw_put(&u, lf_en, 1);
    if (lf_en) {
        bw_put(&u, 1, 1);
        for (int i = 0; i < 4; i++) { bw_put(&u, 1, 1); bw_sbits(&u, (int8_t)pi[0xE5 + i], 6); }
        for (int i = 0; i < 2; i++) { bw_put(&u, 1, 1); bw_sbits(&u, (int8_t)pi[0xE9 + i], 6); }
    }
    bw_put(&u, base_q, 8);
    int dq[3] = {ydc, uvdc, uvac};
    for (int i = 0; i < 3; i++) { if (dq[i]) { bw_put(&u, 1, 1); bw_sbits(&u, dq[i], 4); } else bw_put(&u, 0, 1); }
    bw_put(&u, 0, 1);                                               /* segmentation */
    int sb_cols = (w + 63) / 64, mn = 0, mx = 1;
    while ((64 << mn) < sb_cols) mn++;
    while ((sb_cols >> mx) >= 4) mx++;
    mx--;
    for (int k = mn; k < mx; k++) { if (k < tcols) bw_put(&u, 1, 1); else { bw_put(&u, 0, 1); break; } }
    bw_put(&u, trows != 0, 1); if (trows) bw_put(&u, trows > 1, 1);
    /* ---- compressed header */
    static uint8_t comp[16384];
    BoolW b = {0, 255, -24, comp, 0, sizeof comp};
    bool_write(&b, 0, 128);
    int lossless = !base_q && !ydc && !uvdc && !uvac;
    if (!lossless) {
        bool_lit(&b, tx_mode < 3 ? tx_mode : 3, 2);
        if (tx_mode >= 3) bool_write(&b, tx_mode == 4, 128);
        if (tx_mode == 4) for (int o = 0x470; o < 0x47C; o++) upd(&b, o, probs[o]);
    } else tx_mode = 0;
    int max_tx = tx_mode > 3 ? 3 : tx_mode;
    for (int t = 0; t <= max_tx; t++) {
        int any = 0;
        for (int pl = 0; pl < 2; pl++) for (int r = 0; r < 2; r++) for (int band = 0; band < 6; band++)
            for (int c = 0; c < (band ? 6 : 3); c++) for (int k = 0; k < 3; k++) {
                int o = 0x5A0 + ((((t * 2 + pl) * 2 + r) * 6 + band) * 6 + c) * 4 + k;
                if (probs[o] != g_ctx[o]) any = 1;
            }
        bool_write(&b, any, 128);
        if (any)
            for (int pl = 0; pl < 2; pl++) for (int r = 0; r < 2; r++) for (int band = 0; band < 6; band++)
                for (int c = 0; c < (band ? 6 : 3); c++) for (int k = 0; k < 3; k++) {
                    int o = 0x5A0 + ((((t * 2 + pl) * 2 + r) * 6 + band) * 6 + c) * 4 + k;
                    upd(&b, o, probs[o]);
                }
    }
    for (int o = 0x537; o < 0x53A; o++) upd(&b, o, probs[o]);
    if (!key && !intra_only) {
        for (int i = 0; i < 7; i++) for (int j = 0; j < 3; j++) upd(&b, 0x400 + 4 * i + j, probs[0x400 + 4 * i + j]);
        if (interp == 4) for (int o = 0x52A; o < 0x532; o++) upd(&b, o, probs[o]);
        for (int o = 0x41C; o < 0x420; o++) upd(&b, o, probs[o]);
        int s0 = sbias[1] != 0, s1 = sbias[2] != 0, s2 = sbias[3] != 0;
        if (s0 != s1 || s0 != s2) {
            bool_write(&b, ref_mode != 0, 128);
            if (ref_mode) bool_write(&b, ref_mode == 2, 128);
            if (ref_mode == 2) for (int o = 0x532; o < 0x537; o++) upd(&b, o, probs[o]);
        } else ref_mode = 0;
        if (ref_mode != 1) for (int o = 0x580; o < 0x58A; o++) upd(&b, o, probs[o]);
        if (ref_mode != 0) for (int o = 0x58A; o < 0x58F; o++) upd(&b, o, probs[o]);
        for (int i = 0; i < 4; i++) for (int j = 0; j < 9; j++) { int o = j < 8 ? 0x480 + 8 * i + j : 0x47C + i; upd(&b, o, probs[o]); }
        for (int i = 0; i < 16; i++) for (int j = 0; j < 3; j++) upd(&b, 0x4E0 + 4 * i + j, probs[0x4E0 + 4 * i + j]);
        for (int o = 0x53B; o < 0x53E; o++) upd_mv(&b, o, probs[o]);
        for (int c = 0; c < 2; c++) {
            upd_mv(&b, 0x53E + c, probs[0x53E + c]);
            for (int j = 0; j < 10; j++) upd_mv(&b, 0x54C + 10 * c + j, probs[0x54C + 10 * c + j]);
            upd_mv(&b, 0x540 + c, probs[0x540 + c]);
            for (int j = 0; j < 10; j++) upd_mv(&b, 0x56C + 10 * c + j, probs[0x56C + 10 * c + j]);
        }
        for (int c = 0; c < 2; c++) {
            for (int j = 0; j < 6; j++) upd_mv(&b, 0x560 + 6 * c + j, probs[0x560 + 6 * c + j]);
            for (int j = 0; j < 3; j++) upd_mv(&b, 0x542 + 3 * c + j, probs[0x542 + 3 * c + j]);
        }
        if (hp) for (int c = 0; c < 2; c++) { upd_mv(&b, 0x548 + c, probs[0x548 + c]); upd_mv(&b, 0x54A + c, probs[0x54A + c]); }
    }
    uint32_t csize = bool_finish(&b);
    memcpy(g_ctxs[ctx_idx], g_ctx, NPROB);
    bw_put(&u, csize, 16);
    uint32_t hsize = (u.nbits + 7) / 8;
    if (hsize + csize + ntiles > cap) return 0;
    memcpy(out, hdr, hsize); memcpy(out + hsize, comp, csize); memcpy(out + hsize + csize, tiles, ntiles);
    return hsize + csize + ntiles;
}

/* ---------------------------------------------------------------- frames */
typedef struct Pic { uint32_t surf; int w, h; uint8_t *yuv; uint32_t used; } Pic;   /* decoded frame, I420 */
#define NPICS 24
static Pic g_pics[NPICS]; static uint32_t g_tick;
typedef struct Pending { int valid; uint32_t regs[0x200]; uint8_t pi[0x100]; uint8_t probs[NPROB]; uint8_t *tiles; uint32_t ntiles; } Pending;
static Pending g_pend;
static uint8_t *g_frame_buf; static uint32_t g_frame_cap;

static Pic *pic_slot(uint32_t surf) {
    Pic *victim = &g_pics[0];
    for (int i = 0; i < NPICS; i++) { if (g_pics[i].surf == surf) return &g_pics[i]; if (g_pics[i].used < victim->used) victim = &g_pics[i]; }
    victim->surf = surf;
    return victim;
}
static void decode_pending(int show) {
    if (!g_pend.valid) return;
    g_pend.valid = 0;
    uint32_t need = g_pend.ntiles + 0x8000 + AV_INPUT_BUFFER_PADDING_SIZE;
    if (need > g_frame_cap) { g_frame_cap = need * 2; g_frame_buf = realloc(g_frame_buf, g_frame_cap); }
    uint32_t n = compose(g_pend.regs, g_pend.pi, g_pend.probs, g_pend.tiles, g_pend.ntiles, show, g_frame_buf, g_frame_cap - AV_INPUT_BUFFER_PADDING_SIZE);
    if (!n || !av_load()) return;
    memset(g_frame_buf + n, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    g_pkt->data = g_frame_buf; g_pkt->size = (int)n;
    int r = p_send(g_dec, g_pkt);
    if (r < 0) { static int e; if (e++ < 10) klog("vp9: decoder refused a frame (%d)", r); }
    while (p_receive(g_dec, g_frm) == 0) {
        Pic *p = pic_slot(g_pend.regs[0x10F]);
        int w = g_frm->width, h = g_frm->height;
        if (!p->yuv || p->w != w || p->h != h) { free(p->yuv); p->yuv = malloc((size_t)w * h * 3 / 2); p->w = w; p->h = h; }
        for (int y = 0; y < h; y++) memcpy(p->yuv + (size_t)y * w, g_frm->data[0] + (size_t)y * g_frm->linesize[0], w);
        uint8_t *U = p->yuv + (size_t)w * h, *V = U + (size_t)(w / 2) * (h / 2);
        for (int y = 0; y < h / 2; y++) {
            memcpy(U + (size_t)y * (w / 2), g_frm->data[1] + (size_t)y * g_frm->linesize[1], w / 2);
            memcpy(V + (size_t)y * (w / 2), g_frm->data[2] + (size_t)y * g_frm->linesize[2], w / 2);
        }
        p->used = ++g_tick;
        p_frame_unref(g_frm);
    }
}

/* NVDEC EXECUTE with the VP9 codec: regs = method values; the frame is decoded once we know whether it is shown
   (the next frame's "last frame shown" flag, or the video converter asking for its surface) */
void vp9_execute(const uint32_t *regs, const uint8_t *pi, const uint8_t *probs, const uint8_t *tiles, uint32_t ntiles) {
    uint32_t flags; memcpy(&flags, pi + 0x68, 4);
    decode_pending((flags >> 4) & 1);
    memcpy(g_pend.regs, regs, sizeof g_pend.regs); memcpy(g_pend.pi, pi, sizeof g_pend.pi); memcpy(g_pend.probs, probs, NPROB);
    g_pend.tiles = realloc(g_pend.tiles, ntiles ? ntiles : 1); memcpy(g_pend.tiles, tiles, ntiles); g_pend.ntiles = ntiles;
    g_pend.valid = 1;
}
/* the decoded picture of an NVDEC output surface (IOVA >> 8), or NULL */
const uint8_t *vp9_picture(uint32_t surf, int *w, int *h) {
    if (g_pend.valid && g_pend.regs[0x10F] == surf) decode_pending(1);
    for (int i = 0; i < NPICS; i++) if (g_pics[i].surf == surf && g_pics[i].yuv) { *w = g_pics[i].w; *h = g_pics[i].h; g_pics[i].used = ++g_tick; return g_pics[i].yuv; }
    return NULL;
}

/* ---------------------------------------------------------------- Opus (hwopus service), same libavcodec */
typedef struct OpusDec { AVCodecContext *c; AVPacket *pkt; AVFrame *frm; int channels; } OpusDec;
static SRWLOCK g_avl = SRWLOCK_INIT;
void *opus_dec_new(int channels) {
    AcquireSRWLockExclusive(&g_avl);
    int ok = av_load();
    ReleaseSRWLockExclusive(&g_avl);
    if (!ok) return NULL;
    const AVCodec *codec = p_find_decoder(AV_CODEC_ID_OPUS);
    if (!codec) { klog("opus: no Opus decoder in avcodec"); return NULL; }
    OpusDec *d = calloc(1, sizeof *d);
    d->c = p_alloc_context(codec);
    d->c->sample_rate = 48000;
    p_layout_default(&d->c->ch_layout, channels);
    if (p_open(d->c, codec, NULL) < 0) { klog("opus: cannot open the decoder"); free(d); return NULL; }
    d->pkt = p_packet_alloc(); d->frm = p_frame_alloc(); d->channels = channels;
    return d;
}
void opus_dec_reset(void *dv) { OpusDec *d = dv; if (d) p_flush(d->c); }
/* decodes one Opus packet into interleaved 16-bit samples at 48 kHz; returns samples per channel */
int opus_dec_decode(void *dv, const uint8_t *data, int len, int16_t *out, int max_samples) {
    OpusDec *d = dv;
    if (!d || len <= 0) return 0;
    static uint8_t buf[0x10000 + AV_INPUT_BUFFER_PADDING_SIZE];
    uint8_t *p = len <= 0x10000 ? buf : malloc(len + AV_INPUT_BUFFER_PADDING_SIZE);
    memcpy(p, data, len); memset(p + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    d->pkt->data = p; d->pkt->size = len;
    int total = 0, ch = d->channels;
    if (p_send(d->c, d->pkt) >= 0)
        while (p_receive(d->c, d->frm) == 0) {
            int n = d->frm->nb_samples, fch = d->frm->ch_layout.nb_channels;
            for (int i = 0; i < n && total < max_samples; i++, total++)
                for (int c = 0; c < ch; c++) {
                    int sc = c < fch ? c : fch - 1;
                    float v;
                    switch (d->frm->format) {
                    case AV_SAMPLE_FMT_FLTP: v = ((const float *)d->frm->data[sc])[i]; break;
                    case AV_SAMPLE_FMT_FLT: v = ((const float *)d->frm->data[0])[i * fch + sc]; break;
                    case AV_SAMPLE_FMT_S16P: v = ((const int16_t *)d->frm->data[sc])[i] / 32768.0f; break;
                    default: v = ((const int16_t *)d->frm->data[0])[i * fch + sc] / 32768.0f; break;
                    }
                    int x = (int)(v * 32767.0f); out[total * ch + c] = (int16_t)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
                }
            p_frame_unref(d->frm);
        }
    if (p != buf) free(p);
    return total;
}
