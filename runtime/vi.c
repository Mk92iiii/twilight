/* vi.c - display services (vi:m / vi:s / vi:u), the binder buffer queue (IGraphicBufferProducer as used by
 * Horizon) and the host window that shows presented frames. */
#include <string.h>
#include <stdlib.h>
#include "services.h"
#include "gpu.h"

#define DEF(var, nm, ...) static ServiceDef var = {nm, NULL, {__VA_ARGS__, {0, NULL}}}
#define OPENS(fn, child) static uint32_t fn(Service *s, IpcReq *r) { out_obj(r, service_new(child.name, &child)); return 0; }
static uint32_t ok(Service *s, IpcReq *r) { return 0; }

#define DISPLAY_W 1920
#define DISPLAY_H 1080

/* ================================================================ host window */
static HWND g_wnd;
static volatile LONG g_frames;
static CRITICAL_SECTION g_fb_cs;
/* Linear BGRA frames, triple-buffered: the GPU thread writes a buffer that is neither being painted nor the latest
   ready one, without any lock, then publishes it as ready under g_fb_cs (held for a few instructions); the window
   takes the ready buffer under the lock and scales it out of the lock. (Before: the present waited ~3 ms per frame for
   the window's StretchDIBits.) g_fb = the ready buffer (screenshots, dumps). */
static uint32_t *g_fbs[3]; static int g_fb_ready, g_fb_paint;
static uint32_t *g_fb;
static int g_fb_w = DISPLAY_W, g_fb_h = DISPLAY_H;

/* full screen = borderless window over the whole monitor (SSBU_FULLSCREEN=1 at start, F11 or Alt+Enter to toggle) */
static int g_fullscreen; static WINDOWPLACEMENT g_wp = {sizeof(WINDOWPLACEMENT)};
static void set_fullscreen(HWND h, int on) {
    if (on == g_fullscreen) return;
    if (on) {
        MONITORINFO mi = {sizeof mi};
        GetWindowPlacement(h, &g_wp);
        GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi);
        SetWindowLongA(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    } else {
        SetWindowLongA(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPlacement(h, &g_wp);
        SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }
    g_fullscreen = on;
    ShowCursor(on ? FALSE : TRUE);
    InvalidateRect(h, NULL, FALSE);
    klog("vi: %s", on ? "full screen" : "windowed");
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_ERASEBKGND: return 1;                       /* WM_PAINT covers everything: no flash of the background */
    case WM_KEYDOWN: if (w == VK_F11) { set_fullscreen(h, !g_fullscreen); return 0; } break;
    case WM_SYSKEYDOWN: if (w == VK_RETURN && (l & (1 << 29))) { set_fullscreen(h, !g_fullscreen); return 0; } break;
    case WM_SYSCHAR: if (w == VK_RETURN) return 0; break;   /* no beep on Alt+Enter */
    case WM_SIZE: InvalidateRect(h, NULL, FALSE); break;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        /* keep the 16:9 picture: centred, black bars on the free sides */
        int cw = rc.right, ch = rc.bottom, dw = cw, dh = ch;
        if ((int64_t)cw * g_fb_h > (int64_t)ch * g_fb_w) dw = (int)((int64_t)ch * g_fb_w / g_fb_h); else dh = (int)((int64_t)cw * g_fb_h / g_fb_w);
        int dx = (cw - dw) / 2, dy = (ch - dh) / 2;
        if (dx > 0) { PatBlt(dc, 0, 0, dx, ch, BLACKNESS); PatBlt(dc, dx + dw, 0, cw - dx - dw, ch, BLACKNESS); }
        if (dy > 0) { PatBlt(dc, 0, 0, cw, dy, BLACKNESS); PatBlt(dc, 0, dy + dh, cw, ch - dy - dh, BLACKNESS); }
        BITMAPINFO bi = {0};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = g_fb_w; bi.bmiHeader.biHeight = -g_fb_h;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        EnterCriticalSection(&g_fb_cs);
        g_fb_paint = g_fb_ready; uint32_t *fb = g_fbs[g_fb_paint];   /* this buffer is not written while we paint it */
        LeaveCriticalSection(&g_fb_cs);
        SetStretchBltMode(dc, HALFTONE);
        StretchDIBits(dc, dx, dy, dw, dh, 0, 0, g_fb_w, g_fb_h, fb, &bi, DIB_RGB_COLORS, SRCCOPY);
        EndPaint(h, &ps); return 0; }
    case WM_CLOSE: klog("window closed by the user"); fflush(NULL); ExitProcess(0);
    }
    return DefWindowProcA(h, m, w, l);
}

static DWORD WINAPI window_thread(LPVOID p) {
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wnd_proc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "ssbu_recomp";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassA(&wc);
    RECT rc = {0, 0, 1280, 720}; AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    g_wnd = CreateWindowA("ssbu_recomp", "SSBU recomp", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                          rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, wc.hInstance, NULL);
    klog("vi: host window created");
    { const char *e = getenv("SSBU_FULLSCREEN"); if (e && *e == '1') set_fullscreen(g_wnd, 1); }
    SetTimer(g_wnd, 1, 1000, NULL);
    MSG msg; LONG last = 0;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_TIMER) {
            LONG f = g_frames; char t[96];
            snprintf(t, sizeof t, "SSBU recomp - %ld fps - %ld frames presented", f - last, f); last = f;
            SetWindowTextA(g_wnd, t);
        }
        TranslateMessage(&msg); DispatchMessageA(&msg);
    }
    return 0;
}

/* vsync: the display's vsync event is signalled at 60 Hz */
static uint32_t g_vsync_event;
static DWORD WINAPI vsync_thread(LPVOID p) {
    timeBeginPeriod(1);
    LARGE_INTEGER f, t0, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    for (uint64_t n = 1;; n++) {
        int64_t due = t0.QuadPart + (int64_t)(n * f.QuadPart / 60);
        for (;;) { QueryPerformanceCounter(&t); if (t.QuadPart >= due) break; int64_t ms = (due - t.QuadPart) * 1000 / f.QuadPart; Sleep(ms > 1 ? (DWORD)(ms - 1) : 0); }
        if (g_vsync_event) event_signal(g_vsync_event);
    }
}

static void window_start(void) {
    static int started; if (started) return; started = 1;
    InitializeCriticalSection(&g_fb_cs);
    for (int k = 0; k < 3; k++) {
        g_fbs[k] = calloc((size_t)DISPLAY_W * DISPLAY_H, 4);
        for (int i = 0; i < DISPLAY_W * DISPLAY_H; i++) g_fbs[k][i] = 0xFF202030;   /* dark blue-grey until the first frame */
    }
    g_fb = g_fbs[0];
    CreateThread(NULL, 0, window_thread, NULL, 0, NULL);
    CreateThread(NULL, 0, vsync_thread, NULL, 0, NULL);
}

/* ================================================================ buffer queue (binder) */
typedef struct GBuf { int set; uint32_t words[128]; uint32_t nwords; } GBuf;
static GBuf g_slots[16];
static int g_next_slot;
static uint32_t g_buffer_event;

/* Parcel: header {data_size, data_offset, objects_size, objects_offset} */
typedef struct { uint8_t *data; uint32_t size, pos; } PR;
static uint32_t pr_u32(PR *p) { uint32_t v = 0; if (p->pos + 4 <= p->size) memcpy(&v, p->data + p->pos, 4); p->pos += 4; return v; }
static void pr_token(PR *p) {          /* interface token: strict-mode policy + String16 name */
    pr_u32(p); uint32_t n = pr_u32(p);
    p->pos += ((n + 1) * 2 + 3) & ~3u;
}
typedef struct { uint8_t buf[0x400]; uint32_t n; } PW;
static void pw_u32(PW *w, uint32_t v) { memcpy(w->buf + w->n, &v, 4); w->n += 4; }
static void pw_bytes(PW *w, const void *d, uint32_t n) { memcpy(w->buf + w->n, d, n); w->n += (n + 3) & ~3u; }
static void pw_fence(PW *w) {         /* NvMultiFence: num_fences + 4 x {id, value}: empty = already signalled */
    pw_u32(w, 0); for (int i = 0; i < 8; i++) pw_u32(w, i % 2 ? 0 : 0xFFFFFFFF);
}
static void write_parcel(IpcBuf *ob, PW *w) {
    if (!ob || !ob->size) return;
    uint8_t *o = g_mem + ob->addr; memset(o, 0, ob->size);
    uint32_t hdr[4] = {w->n, 0x10, 0, 0x10 + w->n};
    memcpy(o, hdr, 16);
    memcpy(o + 16, w->buf, w->n < ob->size - 16 ? w->n : ob->size - 16);
}

static void present_slot(int slot);

static void transact(uint32_t binder, uint32_t code, IpcBuf *ib, IpcBuf *ob) {
    PR p = {0}; PW w = {0};
    if (ib && ib->size >= 16) {
        uint32_t *h = (uint32_t *)(g_mem + ib->addr);
        p.data = g_mem + ib->addr + h[1]; p.size = h[0];
    }
    if (p.data) pr_token(&p);
    switch (code) {
    case 1: { /* REQUEST_BUFFER(slot) -> has_buffer, GraphicBuffer, status */
        int slot = (int)pr_u32(&p);
        GBuf *g = (slot >= 0 && slot < 16) ? &g_slots[slot] : NULL;
        pw_u32(&w, g && g->set ? 1 : 0);
        if (g && g->set) pw_bytes(&w, g->words, g->nwords * 4);
        pw_u32(&w, 0); break; }
    case 2: pw_u32(&w, 0); break;                               /* SET_BUFFER_COUNT */
    case 3: { /* DEQUEUE_BUFFER -> slot, has_fence, fence, status */
        int slot = -1;
        for (int i = 0; i < 16 && slot < 0; i++) { int k = (g_next_slot + i) % 16; if (g_slots[k].set) slot = k; }
        if (slot < 0) slot = 0;
        g_next_slot = slot + 1;
        pw_u32(&w, (uint32_t)slot); pw_u32(&w, 1); pw_u32(&w, 0x24); pw_fence(&w); pw_u32(&w, 0); break; }
    case 7: { /* QUEUE_BUFFER(slot, input) -> QueueBufferOutput, status */
        int slot = (int)pr_u32(&p);
        present_slot(slot);
        pw_u32(&w, DISPLAY_W); pw_u32(&w, DISPLAY_H); pw_u32(&w, 0); pw_u32(&w, 0); pw_u32(&w, 0); break; }
    case 8: pw_u32(&w, 0); break;                               /* CANCEL_BUFFER */
    case 9: { /* QUERY(what) -> value, status */
        uint32_t what = pr_u32(&p), v = 0;
        if (what == 0) v = DISPLAY_W; else if (what == 1) v = DISPLAY_H; else if (what == 2) v = 1; /* width/height/format */
        pw_u32(&w, v); pw_u32(&w, 0); break; }
    case 10: /* CONNECT -> QueueBufferOutput {w, h, transform hint, pending}, status */
        pw_u32(&w, DISPLAY_W); pw_u32(&w, DISPLAY_H); pw_u32(&w, 0); pw_u32(&w, 0); pw_u32(&w, 0);
        window_start(); break;
    case 11: pw_u32(&w, 0); break;                              /* DISCONNECT */
    case 14: { /* SET_PREALLOCATED_BUFFER(slot, has_buffer, GraphicBuffer) */
        int slot = (int)pr_u32(&p); uint32_t has = pr_u32(&p);
        if (slot >= 0 && slot < 16 && has) {
            GBuf *g = &g_slots[slot]; g->set = 1;
            g->nwords = (p.size > p.pos ? (p.size - p.pos) / 4 : 0); if (g->nwords > 128) g->nwords = 128;
            memcpy(g->words, p.data + p.pos, g->nwords * 4);
            char line[600]; int n = 0;
            for (uint32_t i = 0; i < g->nwords && i < 48; i++) n += snprintf(line + n, sizeof line - n, "%x ", g->words[i]);
            klog("vi: preallocated buffer slot %d (%u words): %s", slot, g->nwords, line);
        }
        pw_u32(&w, 0); break; }
    default:
        klog("vi: binder %u transaction code %u not handled (status ok)", binder, code);
        pw_u32(&w, 0);
    }
    write_parcel(ob, &w);
}

static uint32_t hos_transact(Service *s, IpcReq *r) {
    uint32_t binder = RIN(uint32_t, 0), code = RIN(uint32_t, 4);
    IpcBuf *ib = (r->na && r->a[0].size) ? &r->a[0] : (r->nx ? &r->x[0] : NULL);
    IpcBuf *ob = (r->nb && r->b[0].size) ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    transact(binder, code, ib, ob);
    return 0;
}
static uint32_t hos_native_handle(Service *s, IpcReq *r) {
    if (!g_buffer_event) g_buffer_event = event_create("buffer available", 1);
    out_copy(r, g_buffer_event); return 0;
}
DEF(hos_binder, "vi:IHOSBinderDriver", {0, hos_transact}, {1, ok}, {2, hos_native_handle}, {3, hos_transact});

/* GraphicBuffer words (Horizon "GBFR" layout): [3] width [4] height [6] format [13] nvmap handle [22] size
 * [30] stride in bytes [34] log2(block height in GOBs) [35] offset in the nvmap buffer */

/* block-linear -> linear for 4-byte pixels. GOB = 64 bytes x 8 rows (512 bytes); a block is 1 GOB wide and
 * (1 << bh_log2) GOBs tall; blocks are laid out row by row. Output is BGRA for GDI (R and B swapped). */
static void deswizzle_rgba8(const uint8_t *src, uint32_t *dst, int w, int h, uint32_t stride, int bh_log2) {
    uint32_t gobs_w = (stride + 63) / 64, bh = 1u << bh_log2, block_bytes = 512 * bh;
    for (int y = 0; y < h; y++) {
        uint32_t brow = (uint32_t)y / (8 * bh), gy = ((uint32_t)y % (8 * bh)) / 8, yy = (uint32_t)y % 8;
        const uint8_t *row = src + (size_t)brow * gobs_w * block_bytes + gy * 512 + (yy / 2) * 64 + (yy % 2) * 16;
        uint32_t *o = dst + (size_t)y * w;
        for (int x = 0; x < w; x += 4) {          /* 4 pixels = 16 contiguous bytes inside a GOB */
            uint32_t xb = (uint32_t)x * 4;
            const uint32_t *p = (const uint32_t *)(row + (xb / 64) * block_bytes + ((xb % 64) / 32) * 256 + ((xb % 32) / 16) * 32);
            for (int k = 0; k < 4 && x + k < w; k++) {
                uint32_t c = p[k];
                o[x + k] = (c & 0xFF00FF00u) | ((c & 0xFF) << 16) | ((c >> 16) & 0xFF) | 0xFF000000u;
            }
        }
    }
}

/* frame pacing: a presented frame is released at most once per 1/60 s, like the real display */
volatile LONG64 g_pace_wait;   /* profile (QPC ticks): time pace_frame waited, printed by vk.c */
volatile LONG64 g_fb_lock_wait;   /* profile (QPC ticks): present waiting for the window's frame lock (g_fb_cs) */
static void pace_frame(void) {
    static LARGE_INTEGER f, next; static int init;
    LARGE_INTEGER t, t0; QueryPerformanceCounter(&t); t0 = t;
    if (!init) { QueryPerformanceFrequency(&f); next = t; init = 1; timeBeginPeriod(1); }
    int64_t period = f.QuadPart / 60;
    if (t.QuadPart > next.QuadPart + 4 * period) next = t;          /* fell far behind: resync, don't burst */
    while (t.QuadPart < next.QuadPart) {
        int64_t ms = (next.QuadPart - t.QuadPart) * 1000 / f.QuadPart;
        Sleep(ms > 1 ? (DWORD)(ms - 1) : 0); QueryPerformanceCounter(&t);
    }
    g_pace_wait += t.QuadPart - t0.QuadPart;
    next.QuadPart += period;
}

static void dump_frame(LONG n) {      /* SSBU_DUMP_FRAME=<n>: write frame n as raw BGRA next to the log */
    static long want = -2;
    if (want == -2) { const char *e = getenv("SSBU_DUMP_FRAME"); want = e ? atol(e) : -1; }
    if (want < 0 || n != want) return;
    FILE *fp = fopen("frame.bgra", "wb");
    if (fp) { fwrite(g_fb, 4, (size_t)g_fb_w * g_fb_h, fp); fclose(fp); klog("vi: frame %ld dumped to frame.bgra (%dx%d)", n, g_fb_w, g_fb_h); }
}

/* ---- screenshots on request (SSBU_CTL "SHOT <path>"): uncompressed PNG (stored deflate blocks), RGB */
static char g_shot_path[MAX_PATH]; static volatile LONG g_shot_req;
void vi_request_shot(const char *path) { snprintf(g_shot_path, sizeof g_shot_path, "%s", path); InterlockedExchange(&g_shot_req, 1); }
static uint32_t png_crc(uint32_t c, const uint8_t *p, size_t n) {
    static uint32_t t[256]; static int init;
    if (!init) { for (uint32_t i = 0; i < 256; i++) { uint32_t v = i; for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1; t[i] = v; } init = 1; }
    c = ~c; while (n--) c = t[(c ^ *p++) & 0xFF] ^ (c >> 8); return ~c;
}
static void png_chunk(FILE *f, const char *type, const uint8_t *d, uint32_t n) {
    uint8_t be[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
    fwrite(be, 1, 4, f); fwrite(type, 1, 4, f); if (n) fwrite(d, 1, n, f);
    uint32_t c = png_crc(png_crc(0, (const uint8_t *)type, 4), d, n);
    uint8_t cb[4] = {(uint8_t)(c >> 24), (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c}; fwrite(cb, 1, 4, f);
}
static void write_shot(void) {
    int w = g_fb_w, h = g_fb_h; size_t row = (size_t)w * 3 + 1, raw_n = row * h;
    uint8_t *raw = malloc(raw_n);
    for (int y = 0; y < h; y++) {
        uint8_t *r = raw + row * y; r[0] = 0;
        for (int x = 0; x < w; x++) { uint32_t p = g_fb[(size_t)y * w + x]; r[1 + 3 * x] = (uint8_t)(p >> 16); r[2 + 3 * x] = (uint8_t)(p >> 8); r[3 + 3 * x] = (uint8_t)p; }
    }
    size_t nblk = (raw_n + 65534) / 65535, zn = 2 + raw_n + nblk * 5 + 4;
    uint8_t *z = malloc(zn), *o = z; *o++ = 0x78; *o++ = 0x01;
    uint32_t a = 1, bsum = 0;
    for (size_t i = 0; i < raw_n; i++) { a = (a + raw[i]) % 65521; bsum = (bsum + a) % 65521; }
    for (size_t p = 0; p < raw_n; p += 65535) {
        uint16_t len = (uint16_t)(raw_n - p < 65535 ? raw_n - p : 65535);
        *o++ = p + len >= raw_n; *o++ = (uint8_t)len; *o++ = (uint8_t)(len >> 8); *o++ = (uint8_t)~len; *o++ = (uint8_t)(~len >> 8);
        memcpy(o, raw + p, len); o += len;
    }
    uint32_t ad = (bsum << 16) | a; *o++ = (uint8_t)(ad >> 24); *o++ = (uint8_t)(ad >> 16); *o++ = (uint8_t)(ad >> 8); *o++ = (uint8_t)ad;
    FILE *f = fopen(g_shot_path, "wb");
    if (f) {
        fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
        uint8_t ih[13] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w, (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0};
        png_chunk(f, "IHDR", ih, 13); png_chunk(f, "IDAT", z, (uint32_t)(o - z)); png_chunk(f, "IEND", NULL, 0);
        fclose(f); klog("vi: screenshot %s (%dx%d)", g_shot_path, w, h);
    } else klog("vi: cannot write screenshot %s", g_shot_path);
    free(raw); free(z);
}

void gpu_call_ordered(void (*fn)(int), int arg);
static void present_slot_now(int slot);
/* ---- JOURNAL (temporary debug aid, remove when done: search "JOURNAL"): which screen is the game on?
   Guessed from a few pixels of the ready frame every 10 frames: css (character select), pause:N (N = highlighted row,
   -1 none), black, other. Logged on change (SSBU_JOURNAL=1) and available to ctl "WAIT <scene> <ms>". */
static char g_scene[16] = "none";
const char *vi_scene(void) { return g_scene; }
static void journal_scene(const uint32_t *fb, int w, int h) {
    if (w != 1920 || h != 1080) return;
    #define PX(x, y) (fb[(size_t)(y) * w + (x)])
    #define RGB(p) (int)((p) >> 16 & 255), (int)((p) >> 8 & 255), (int)((p) & 255)
    char tag[16]; int r, g, b;
    r = (int)(PX(880, 30) >> 16 & 255); g = (int)(PX(880, 30) >> 8 & 255); b = (int)(PX(880, 30) & 255);
    uint32_t p2 = PX(400, 60); int r2 = (int)(p2 >> 16 & 255), g2 = (int)(p2 >> 8 & 255), b2 = (int)(p2 & 255);   /* yellow banner (the stage grid has the first pixel yellow too) */
    if (r > 235 && g > 190 && g < 235 && b < 40 && r2 > 235 && g2 > 190 && g2 < 235 && b2 < 40) strcpy(tag, "css");
    else if (({ uint32_t a = PX(1275, 30), c = PX(1400, 30), e = PX(1180, 50);
               (a >> 16 & 255) < 30 && (a >> 8 & 255) < 30 && (a & 255) < 30 && (c >> 16 & 255) < 30 && (c >> 8 & 255) < 30 && (c & 255) < 30 &&
               (e >> 16 & 255) < 30 && (e >> 8 & 255) < 30 && (e & 255) < 30 && (PX(20, 20) >> 16 & 255) > 150 && (PX(20, 20) >> 8 & 255) < 80 && (PX(20, 20) & 255) < 90; })) strcpy(tag, "stages");    /* black "Standard" tab */
    else if (({ uint32_t a = PX(1500, 215); (a >> 16 & 255) < 40 && (a >> 8 & 255) < 80 && (a & 255) > 130; })) strcpy(tag, "rules");   /* blue "Temps" panel */
    else {
        int dark = 0; static const int py[3] = {400, 600, 720};
        for (int i = 0; i < 3; i++) { uint32_t p = PX(1890, py[i]); if ((p >> 16 & 255) < 20 && (p >> 8 & 255) < 20 && (p & 255) < 20) dark++; }
        static const int rows[5] = {275, 410, 545, 677, 810}; int sel = -1;
        for (int i = 0; i < 5; i++) { uint32_t p = PX(1890, rows[i]); if ((p & 255) > 200 && (p >> 8 & 255) > 150 && (p >> 16 & 255) < 60) sel = i; }
        if (sel >= 0 && dark >= 1) snprintf(tag, sizeof tag, "pause:%d", sel);
        else if (dark == 3) strcpy(tag, "pause:-1");
        else {
            uint64_t sum = 0; for (int i = 0; i < 64; i++) { uint32_t p = PX(30 + i * 29, 30 + (i % 8) * 130); sum += (p >> 16 & 255) + (p >> 8 & 255) + (p & 255); }
            strcpy(tag, sum < 64 * 24 ? "black" : "other");
        }
    }
    if (strcmp(tag, g_scene)) {
        static int on = -1; if (on < 0) on = getenv("SSBU_JOURNAL") != NULL;
        if (on) klog("J: scene %s -> %s (frame %ld)", g_scene, tag, (long)g_frames);
        strcpy(g_scene, tag);
    }
    #undef PX
    #undef RGB
}

/* QUEUE_BUFFER: shown once the GPU thread has processed the frame's commands */
static void present_slot(int slot) { gpu_call_ordered(present_slot_now, slot); }
static void present_slot_now(int slot) {
    LONG n = InterlockedIncrement(&g_frames);
    if (n == 1) klog("vi: FIRST FRAME presented (slot %d)", slot);
    GBuf *g = (slot >= 0 && slot < 16 && g_slots[slot].set) ? &g_slots[slot] : NULL;
    if (g && g_fb && g->nwords > 35) {
        uint32_t w = g->words[3], h = g->words[4], handle = g->words[13], stride = g->words[30], bh = g->words[34];
        uint64_t a = gpu_nvmap_addr(handle);
        if (a && w == (uint32_t)g_fb_w && h == (uint32_t)g_fb_h && bh <= 5) {
            LARGE_INTEGER l0, l1; QueryPerformanceCounter(&l0);
            EnterCriticalSection(&g_fb_cs);              /* pick a free buffer: neither painted nor ready */
            int wi = 0; while (wi == g_fb_paint || wi == g_fb_ready) wi++;
            LeaveCriticalSection(&g_fb_cs);
            QueryPerformanceCounter(&l1); g_fb_lock_wait += l1.QuadPart - l0.QuadPart;
            int r = vk_present(a + g->words[35], g_fbs[wi], (int)w, (int)h);   /* GPU surface, else guest memory */
            if (!r) deswizzle_rgba8(g_mem + a + g->words[35], g_fbs[wi], (int)w, (int)h, stride, (int)bh);
            if (r != 1) {                                /* a new image was written: publish it */
                EnterCriticalSection(&g_fb_cs); g_fb_ready = wi; g_fb = g_fbs[wi]; LeaveCriticalSection(&g_fb_cs);
            }
            dump_frame(n);
            if (n % 10 == 0) journal_scene(g_fb, (int)w, (int)h);   /* JOURNAL */
            if (g_shot_req && InterlockedExchange(&g_shot_req, 0)) write_shot();
        } else if (n == 1) klog("vi: cannot show slot %d (handle %#x addr %#llx %ux%u)", slot, handle, (unsigned long long)a, w, h);
    }
    if (g_wnd) InvalidateRect(g_wnd, NULL, FALSE);
    pace_frame();
}

/* ================================================================ display services */
static uint32_t ads_open_display(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 1); return 0; }
static uint32_t ads_resolution(Service *s, IpcReq *r) { ROUT(uint64_t, 0, DISPLAY_W); ROUT(uint64_t, 8, DISPLAY_H); return 0; }
static uint32_t ads_list_displays(Service *s, IpcReq *r) {
    IpcBuf *o = r->nb ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    if (o && o->size >= 0x60) { uint8_t *d = g_mem + o->addr; memset(d, 0, 0x60); memcpy(d, "Default", 7);
        *(uint64_t *)(d + 0x40) = 1; *(uint64_t *)(d + 0x48) = 1; *(uint64_t *)(d + 0x50) = DISPLAY_W; *(uint64_t *)(d + 0x58) = DISPLAY_H; }
    ROUT(uint64_t, 0, 1); return 0;
}
static uint32_t ads_open_layer(Service *s, IpcReq *r) {
    /* native window parcel: flattened binder object pointing at the "dispdrv" buffer queue (binder id 1) */
    IpcBuf *o = r->nb ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    /* data = one flat binder object (0x28 bytes: type 2 = remote handle, +8 handle = binder id 1, "dispdrv");
     * the objects array lists its offset (0) so Parcel::readStrongBinder accepts it */
    uint32_t parcel[15] = {0};
    parcel[0] = 0x28; parcel[1] = 0x10; parcel[2] = 4; parcel[3] = 0x38;   /* header */
    parcel[4] = 2;    /* type */  parcel[5] = 1; /* pid */ parcel[6] = 1; /* handle = binder id */
    memcpy(&parcel[10], "dispdrv", 8);
    parcel[14] = 0;   /* objects[0] = offset of the binder object in the data */
    if (o) { memset(g_mem + o->addr, 0, o->size); memcpy(g_mem + o->addr, parcel, o->size < sizeof parcel ? o->size : sizeof parcel); }
    ROUT(uint64_t, 0, sizeof parcel);
    klog("vi: layer opened (binder 1 = buffer queue)");
    window_start();
    return 0;
}
static uint32_t ads_vsync_event(Service *s, IpcReq *r) {
    if (!g_vsync_event) g_vsync_event = event_create("vsync", 0);
    out_copy(r, g_vsync_event); window_start(); return 0;
}
static uint32_t ads_convert_scaling(Service *s, IpcReq *r) { ROUT(uint64_t, 0, RIN(uint32_t, 0)); return 0; }
static uint32_t ads_create_stray(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 1); return ads_open_layer(s, r); }
static uint32_t ads_layer_id(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 1); return 0; }
static uint32_t ads_u32_zero(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
DEF(vi_system, "vi:ISystemDisplayService", {1200, ads_u32_zero}, {2205, ok}, {2207, ok}, {2312, ads_create_stray},
    {3200, ads_resolution}, {3201, ok});
DEF(vi_manager, "vi:IManagerDisplayService", {1102, ads_resolution}, {2010, ads_layer_id}, {2011, ok}, {2300, ok},
    {2301, ok}, {6000, ok}, {6001, ok}, {6002, ok}, {7000, ok});
OPENS(ads_relay, hos_binder) OPENS(ads_system, vi_system) OPENS(ads_manager, vi_manager)
DEF(vi_appdisp, "vi:IApplicationDisplayService", {100, ads_relay}, {101, ads_system}, {102, ads_manager},
    {103, ads_relay}, {1000, ads_list_displays}, {1010, ads_open_display}, {1011, ads_open_display}, {1020, ok},
    {1101, ok}, {1102, ads_resolution}, {2020, ads_open_layer}, {2021, ok}, {2030, ads_create_stray}, {2031, ok},
    {2101, ok}, {2102, ads_convert_scaling}, {5202, ads_vsync_event}, {5203, ads_vsync_event});
OPENS(vi_get_display_service, vi_appdisp)
DEF(vi_m_def, "vi:m", {0, vi_get_display_service}, {1, vi_get_display_service}, {2, vi_get_display_service});
static ServiceDef vi_s_def, vi_u_def;

void vi_register(void) {
    vi_s_def = vi_m_def; vi_s_def.name = "vi:s"; vi_u_def = vi_m_def; vi_u_def.name = "vi:u";
    service_register(&vi_m_def); service_register(&vi_s_def); service_register(&vi_u_def);
}
