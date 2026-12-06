/* hid.c - keeps the HID shared memory alive like the system does and feeds player 1 from the PC.
 *
 * Every input section is a ring buffer ("lifo") of samples that the system advances at 60 Hz; the sdk only reports
 * a state once samples exist, so the headers must be valid even with no input device. Layout = pre-13.0 firmware
 * (public documentation; same as Ryujinx' HID shared memory types).
 *
 * Players 1 to 4 are Pro Controllers (npad style FullKey): player k is the k-th game controller found (SDL2, else
 * XInput pad k-1). Player 1 is always connected and also reads the keyboard while the game window has the focus;
 * players 2-4 are connected when their controller first appears (the npad style set update event tells the game). XInput buttons are mapped by position (bottom face button = B, right = A, as on the
 * console); keyboard defaults follow Ryujinx: WASD left stick, IJKL right stick, arrows d-pad, Z/X/C/V = A/B/X/Y,
 * E/U = L/R, Q/O = ZL/ZR, Enter or '+' = Plus, '-' = Minus. */
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "kernel.h"

#define LIFO_ENTRIES 17
typedef struct Section { uint32_t offset, entry_size; int two_sampling; } Section;
static const Section k_sections[] = {
    {0x0000, 0x28,  1},   /* debug pad */
    {0x0400, 0x298, 1},   /* touch screen: sampling, sampling2, count, 16 touches x 0x28 */
    {0x3400, 0x30,  1},   /* mouse */
    {0x3800, 0x38,  1},   /* keyboard */
    {0x4C00, 0x18,  1},   /* home button */
    {0x4E00, 0x18,  1},   /* sleep button */
    {0x5000, 0x18,  1},   /* capture button */
};
static uint64_t g_base;          /* guest address where the game mapped the shared memory */
static uint64_t g_sample;

static void lifo_write(const Section *s, uint64_t sample) {
    uint64_t h = g_base + s->offset;
    uint64_t latest = sample % LIFO_ENTRIES;
    uint64_t e = h + 0x20 + latest * s->entry_size;
    memset(g_mem + e, 0, s->entry_size);
    WR64(e, sample);
    if (s->two_sampling) WR64(e + 8, sample);
    /* header: timestamp, total entries, latest index, valid entry count */
    WR64(h + 0x00, ticks_now());
    WR64(h + 0x08, LIFO_ENTRIES);
    WR64(h + 0x10, latest);
    WR64(h + 0x18, sample + 1 < LIFO_ENTRIES ? sample + 1 : LIFO_ENTRIES);
}

/* ---------------------------------------------------------------- npads */
#define NPAD_BASE        0x9A00
#define NPAD_SIZE        0x5000
#define NPAD_COUNT       10          /* No1..No8, Handheld (index 8), Other (index 9) */
/* NpadInternalState offsets */
#define NP_STYLE_SET     0x0000
#define NP_JOY_ASSIGN    0x0004
#define NP_FULLKEY_COLOR 0x0008      /* attribute, body, buttons */
#define NP_JOY_COLOR     0x0014      /* attribute, left body, left buttons, right body, right buttons */
#define NP_COMMON_LIFOS  0x0028      /* FullKey, Handheld, JoyDual, JoyLeft, JoyRight, Palma, SystemExt */
#define COMMON_LIFO_SIZE 0x350       /* 0x20 header + 17 x (u64 sampling + NpadCommonState 0x28) */
#define COMMON_ENTRY     0x30
#define NP_SIXAXIS_LIFOS 0x1758      /* 6 lifos */
#define SIXAXIS_LIFO_SIZE 0x708      /* 0x20 + 17 x (u64 sampling + SixAxisSensorState 0x60) */
#define SIXAXIS_ENTRY    0x68
#define NP_DEVICE_TYPE   0x4188
#define NP_SYS_PROPS     0x4190
#define NP_BATTERY       0x419C      /* dual, left, right */
#define NP_FOOTER_TYPE   0x41AC
#define NP_GC_TRIGGER    0x4228
#define GC_LIFO_ENTRY    0x18
/* lifos written the way the system (and Ryujinx) does: 16 live slots, count capped at 15 */
#define NPAD_LIFO_MAX    16

enum { BTN_A = 1 << 0, BTN_B = 1 << 1, BTN_X = 1 << 2, BTN_Y = 1 << 3, BTN_LS = 1 << 4, BTN_RS = 1 << 5, BTN_L = 1 << 6,
       BTN_R = 1 << 7, BTN_ZL = 1 << 8, BTN_ZR = 1 << 9, BTN_PLUS = 1 << 10, BTN_MINUS = 1 << 11, BTN_LEFT = 1 << 12,
       BTN_UP = 1 << 13, BTN_RIGHT = 1 << 14, BTN_DOWN = 1 << 15, BTN_LS_LEFT = 1 << 16, BTN_LS_UP = 1 << 17,
       BTN_LS_RIGHT = 1 << 18, BTN_LS_DOWN = 1 << 19, BTN_RS_LEFT = 1 << 20, BTN_RS_UP = 1 << 21, BTN_RS_RIGHT = 1 << 22,
       BTN_RS_DOWN = 1 << 23 };

static uint64_t npad_addr(int i) { return g_base + NPAD_BASE + (uint64_t)i * NPAD_SIZE; }

/* append one sample; `obj` is the state without its leading u64 sampling number, which is filled in here
 * (sampling_at: byte offset of the sampling number inside the state) */
static void npad_lifo_write(uint64_t h, uint32_t entry, const void *obj, uint32_t size, uint32_t sampling_at) {
    uint64_t idx = RD64(h + 0x10), cnt = RD64(h + 0x18);
    uint64_t prev = cnt ? RD64(h + 0x20 + idx * entry) : 0;
    uint64_t next = (idx + 1) % NPAD_LIFO_MAX, e = h + 0x20 + next * entry, sn = prev + 1;
    memcpy(g_mem + e + 8, obj, size);
    WR64(e + 8 + sampling_at, sn);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    WR64(e, sn);
    WR64(h + 0x08, NPAD_LIFO_MAX);
    __atomic_store_n((uint64_t *)(g_mem + h + 0x10), next, __ATOMIC_RELEASE);
    if (cnt < NPAD_LIFO_MAX - 1) WR64(h + 0x18, cnt + 1);
}

static void npad_connect_pro(int i) {
    uint64_t n = npad_addr(i);
    memset(g_mem + n, 0, NPAD_SIZE);
    WR32(n + NP_JOY_ASSIGN, 0);                          /* dual */
    WR32(n + NP_FULLKEY_COLOR + 0, 0);                   /* colours valid */
    WR32(n + NP_FULLKEY_COLOR + 4, 0x2D2D2D);            /* body */
    WR32(n + NP_FULLKEY_COLOR + 8, 0xE6E6E6);            /* buttons */
    WR32(n + NP_JOY_COLOR + 0, 2);                       /* no joy-con */
    WR32(n + NP_DEVICE_TYPE, 1);                         /* FullKey */
    WR64(n + NP_SYS_PROPS, (1 << 3) | (1 << 4) | (1 << 5) | (1 << 11) | (1 << 13) | (1 << 14));
    WR32(n + NP_BATTERY + 0, 4); WR32(n + NP_BATTERY + 4, 4); WR32(n + NP_BATTERY + 8, 4);
    WR8(n + NP_FOOTER_TYPE, 3);                          /* Switch Pro Controller */
    WR32(n + NP_STYLE_SET, 1);                           /* FullKey: written last, the sdk keys off it */
}

/* ---------------------------------------------------------------- PC input */
typedef struct { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; } XPadState;
typedef DWORD (WINAPI *XInputGetStateFn)(DWORD, void *);
static XInputGetStateFn g_xget;

/* ---- SDL2 game controllers (PlayStation DualShock 4 / DualSense, Xbox, Switch Pro, ...), loaded from SDL2.dll next
 * to the exe. Used instead of XInput when present. Button positions follow the Switch layout: bottom face button
 * (cross / A) = B, right (circle / B) = A, left (square / X) = Y, top (triangle / Y) = X. */
typedef struct SdlApi {
    int (*Init)(uint32_t);
    int (*SetHint)(const char *, const char *);
    int (*NumJoysticks)(void);
    int (*IsGameController)(int);
    void *(*Open)(int);
    void (*Close)(void *);
    int (*Attached)(void *);
    uint8_t (*Button)(void *, int);
    int16_t (*Axis)(void *, int);
    void (*Pump)(void);
    const char *(*Name)(void *);
    const char *(*GetError)(void);
} SdlApi;
static SdlApi g_sdl;
static __thread int t_hid_thread;      /* SDL is only touched from the 60 Hz hid thread */
static void xstick(SHORT x, SHORT y, int dz, double *ox, double *oy);
#define MAX_PLAYERS 4
static void *g_pads[MAX_PLAYERS];      /* SDL controller of each player (NULL: none) */
static int sdl_load(void) {
    klog("hid: loading SDL2.dll");
    HMODULE m = LoadLibraryA("SDL2.dll");
    klog("hid: SDL2.dll %s", m ? "loaded" : "not found");
    if (!m) return 0;
#define SDLF(f, n) if (!(*(FARPROC *)&g_sdl.f = GetProcAddress(m, n))) return 0
    SDLF(Init, "SDL_Init"); SDLF(SetHint, "SDL_SetHint"); SDLF(NumJoysticks, "SDL_NumJoysticks");
    SDLF(IsGameController, "SDL_IsGameController"); SDLF(Open, "SDL_GameControllerOpen"); SDLF(Close, "SDL_GameControllerClose");
    SDLF(Attached, "SDL_GameControllerGetAttached"); SDLF(Button, "SDL_GameControllerGetButton");
    SDLF(Axis, "SDL_GameControllerGetAxis"); SDLF(Pump, "SDL_PumpEvents"); SDLF(Name, "SDL_GameControllerName");
    SDLF(GetError, "SDL_GetError");
#undef SDLF
    g_sdl.SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
    g_sdl.SetHint("SDL_JOYSTICK_HIDAPI_PS4", "1");
    g_sdl.SetHint("SDL_JOYSTICK_HIDAPI_PS5", "1");
    g_sdl.SetHint("SDL_JOYSTICK_HIDAPI_PS4_RUMBLE", "1");   /* Bluetooth DS4: full reports (needed for sticks/triggers) */
    klog("hid: SDL_Init...");
    if (g_sdl.Init(0x00002000u /* SDL_INIT_GAMECONTROLLER */) != 0) { klog("hid: SDL_Init failed: %s", g_sdl.GetError()); return 0; }
    return 1;
}
/* called once per tick on the hid thread (SDL must be initialised and pumped there): drops unplugged controllers and
 * gives new ones the first free player slot. Returns 1 when SDL drives the controllers. */
static int sdl_poll(void) {
    static int state = -1;          /* -1 not tried, 0 unavailable, 1 ready */
    if (!t_hid_thread) return state > 0;
    static unsigned scan;
    if (state < 0) { state = sdl_load(); klog("hid: SDL2 game controllers %s", state ? "enabled" : "unavailable (SDL2.dll not found), XInput only"); }
    if (!state) return 0;
    g_sdl.Pump();
    for (int p = 0; p < MAX_PLAYERS; p++)
        if (g_pads[p] && !g_sdl.Attached(g_pads[p])) { klog("hid: player %d controller disconnected", p + 1); g_sdl.Close(g_pads[p]); g_pads[p] = NULL; }
    if ((scan++ % 30) == 0)
        for (int i = 0; i < g_sdl.NumJoysticks(); i++) {
            if (!g_sdl.IsGameController(i)) continue;
            void *c = g_sdl.Open(i);         /* an already open controller comes back as the same pointer (ref counted) */
            if (!c) continue;
            int have = 0, free_p = -1;
            for (int p = 0; p < MAX_PLAYERS; p++) { if (g_pads[p] == c) have = 1; if (!g_pads[p] && free_p < 0) free_p = p; }
            if (have || free_p < 0) { g_sdl.Close(c); continue; }
            g_pads[free_p] = c; klog("hid: player %d controller: %s", free_p + 1, g_sdl.Name(c));
        }
    return 1;
}
static int sdl_read(int p, uint64_t *bout, double *lx, double *ly, double *rx, double *ry) {
    void *pad = g_pads[p];
    if (!pad) return 0;
    enum { A, B, X, Y, BACK, GUIDE, START, LS, RS, LB, RB, UP, DOWN, LEFT, RIGHT };
    static const struct { int sdl; uint64_t sw; } map[] = {
        {A, BTN_B}, {B, BTN_A}, {X, BTN_Y}, {Y, BTN_X}, {BACK, BTN_MINUS}, {START, BTN_PLUS}, {LS, BTN_LS}, {RS, BTN_RS},
        {LB, BTN_L}, {RB, BTN_R}, {UP, BTN_UP}, {DOWN, BTN_DOWN}, {LEFT, BTN_LEFT}, {RIGHT, BTN_RIGHT}};
    uint64_t b = 0;
    for (size_t i = 0; i < sizeof map / sizeof *map; i++) if (g_sdl.Button(pad, map[i].sdl)) b |= map[i].sw;
    if (g_sdl.Axis(pad, 4) > 8000) b |= BTN_ZL;
    if (g_sdl.Axis(pad, 5) > 8000) b |= BTN_ZR;
    *bout |= b;
    xstick(g_sdl.Axis(pad, 0), (SHORT)-(g_sdl.Axis(pad, 1) + 1), 7849, lx, ly);   /* SDL: +y is down */
    xstick(g_sdl.Axis(pad, 2), (SHORT)-(g_sdl.Axis(pad, 3) + 1), 8689, rx, ry);
    return 1;
}

static int game_has_focus(void) {
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}
static int key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static int32_t clamp_stick(double v) { return v > 32767 ? 32767 : v < -32767 ? -32767 : (int32_t)v; }

/* deadzone + rescale of a raw XInput stick */
static void xstick(SHORT x, SHORT y, int dz, double *ox, double *oy) {
    double fx = x, fy = y, m = sqrt(fx * fx + fy * fy);
    if (m < dz) { *ox = *oy = 0; return; }
    double s = (m - dz) / (32767.0 - dz) / m * 32767.0;
    *ox = fx * s; *oy = fy * s;
}

/* SSBU_CTL=<file> (automated tests): commands appended to the file while the game runs are executed in order.
     "<keys> <ms>"  hold keys for ms, then release for 100 ms. keys joined by '+': A B X Y L R ZL ZR PLUS MINUS
                    UP DOWN LEFT RIGHT (d-pad), LL LR LU LD (left stick), RL RR RU RD (right stick), NONE
     "PLAYER <k>"   the following key commands go to player k (1-4)
     "CONNECT <k>"  connect player k's npad as if a controller had been plugged in
     "SHOT <path>"  save the next presented frame as a PNG
     "STATS"        write the renderer statistics to the log
   Every finished command is logged as "ctl: done <n> <command>". */
void vi_request_shot(const char *path);
void gpu_dump_stats(void);
void gpu_mapdiff(void);
void kmemdiff(void);
void vk_debug_request(int n);
void vk_set_cinema(int on);          /* ctl CINEMA 0|1: "mode cinema" filter off / on */
void vk_surf_request(void);
void kdump_threads(void);
void kwatch(uint64_t guest, uint64_t len);
void vk_skip_fs(uint64_t h);
void vk_stencil_enable(int on);
uint64_t gpu_translate_span(uint64_t va, uint64_t *avail);
const char *vi_scene(void);   /* JOURNAL */
static int g_ctl_player;                   /* ctl "PLAYER k": the scripted input goes to player k (default 1) */
static volatile LONG g_force_connect[MAX_PLAYERS];   /* ctl "CONNECT k": connect player k as if a controller appeared */
static void ctl_apply(uint64_t *b, double *lx, double *ly, double *rx, double *ry) {
    static int on = -1; static const char *path; static long off; static ULONGLONG next_read, until; static int phase, ndone;
    static char q[512][160]; static int qh, qt; static char cur[160];
    static uint64_t hold; static double hl[4];
    if (on < 0) { path = getenv("SSBU_CTL"); on = path && *path; }
    if (!on) return;
    ULONGLONG now = GetTickCount64();
    if (now >= next_read) {
        next_read = now + 100;
        FILE *f = fopen(path, "rb");
        if (f) {
            fseek(f, off, SEEK_SET);
            char line[160];
            while (fgets(line, sizeof line, f)) {
                size_t n = strlen(line);
                if (!n || line[n - 1] != '\n') break;          /* incomplete line: read it next time */
                off += (long)n;
                while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = 0;
                if (n && qh - qt < 512) strcpy(q[qh++ % 512], line);
            }
            fclose(f);
        }
    }
    if (phase == 3) {   /* JOURNAL: WAIT <scene> <ms> */
        char tg[40]; int t_ms = 0; sscanf(cur + 5, "%39s %d", tg, &t_ms);
        if (!strcmp(vi_scene(), tg)) { phase = 0; klog("ctl: wait %s reached", tg); klog("ctl: done %d %s", ++ndone, cur); }
        else if (now >= until) { phase = 0; klog("ctl: wait %s TIMEOUT (scene is %s)", tg, vi_scene()); klog("ctl: done %d %s", ++ndone, cur); }
    }
    if (phase && phase != 3 && now >= until) {
        if (phase == 1) { phase = 2; until = now + 100; hold = 0; memset(hl, 0, sizeof hl); }
        else { phase = 0; klog("ctl: done %d %s", ++ndone, cur); }
    }
    while (!phase && qt < qh) {
        strcpy(cur, q[qt++ % 512]);
        if (!strncmp(cur, "WAIT ", 5)) { char tg[40]; int t_ms = 10000; sscanf(cur + 5, "%39s %d", tg, &t_ms); phase = 3; until = now + (ULONGLONG)t_ms; break; }   /* JOURNAL */
        if (!strncmp(cur, "SHOT ", 5)) { vi_request_shot(cur + 5); klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strncmp(cur, "DEBUG ", 6)) { vk_debug_request(atoi(cur + 6)); klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strncmp(cur, "GPUDUMP ", 8)) {     /* GPUDUMP <gpu va> <size> <path>: raw guest memory behind a GPU address */
            unsigned long long va = 0, size = 0; char path[160] = {0};
            if (sscanf(cur + 8, "%llx %llx %159[^\n]", &va, &size, path) == 3) {
                uint64_t avail = 0, a = gpu_translate_span(va, &avail);
                if (a && size <= avail) { FILE *f = fopen(path, "wb"); if (f) { fwrite(g_mem + a, 1, size, f); fclose(f); } klog("ctl: gpudump %#llx -> guest %#llx", va, (unsigned long long)a); }
                else klog("ctl: gpudump %#llx not mapped (avail %#llx)", va, (unsigned long long)avail);
            }
            klog("ctl: done %d %s", ++ndone, cur); continue;
        }
        if (!strncmp(cur, "PLAYER ", 7)) { int k = atoi(cur + 7); if (k >= 1 && k <= MAX_PLAYERS) g_ctl_player = k - 1; klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strncmp(cur, "CONNECT ", 8)) { int k = atoi(cur + 8); if (k >= 1 && k <= MAX_PLAYERS) g_force_connect[k - 1] = 1; klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strncmp(cur, "CINEMA ", 7)) { vk_set_cinema(atoi(cur + 7)); klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strncmp(cur, "SKIPFS ", 7)) { vk_skip_fs(strtoull(cur + 7, NULL, 16)); klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strncmp(cur, "STENCIL ", 8)) { vk_stencil_enable(atoi(cur + 8)); klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strncmp(cur, "WATCH ", 6)) {      /* WATCH <gpu va> <len>: report the code writing there */
            unsigned long long va = 0, len = 0;
            if (sscanf(cur + 6, "%llx %llx", &va, &len) == 2) { uint64_t avail = 0, g = gpu_translate_span(va, &avail); if (g) kwatch(g, len); }
            klog("ctl: done %d %s", ++ndone, cur); continue;
        }
        if (!strcmp(cur, "THREADS")) { kdump_threads(); klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strcmp(cur, "SURF")) { vk_surf_request(); klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strncmp(cur, "GDUMP ", 6)) {      /* GDUMP <guest addr> <len> <path>: raw guest memory to a file */
            unsigned long long ga = 0, len = 0; char path[400] = "";
            if (sscanf(cur + 6, "%llx %llx %399s", &ga, &len, path) == 3) { FILE *f = fopen(path, "wb"); if (f) { fwrite(g_mem + ga, 1, len, f); fclose(f); } }
            klog("ctl: done %d %s", ++ndone, cur); continue;
        }
        if (!strncmp(cur, "FINDQ ", 6)) {      /* FINDQ <lo> <hi>: u64 values in [lo, hi) in guest memory */
            unsigned long long lo = 0, hi = 0; void kfindq(uint64_t, uint64_t);
            if (sscanf(cur + 6, "%llx %llx", &lo, &hi) == 2) kfindq(lo, hi);
            klog("ctl: done %d %s", ++ndone, cur); continue;
        }
        if (!strncmp(cur, "FIND ", 5)) {       /* FIND <guest addr> <len>: other copies of these bytes */
            unsigned long long ga = 0, len = 0; void kfind(uint64_t, uint32_t);
            if (sscanf(cur + 5, "%llx %llx", &ga, &len) == 2) kfind(ga, (uint32_t)len);
            klog("ctl: done %d %s", ++ndone, cur); continue;
        }
        if (!strncmp(cur, "SHADOWTEST ", 11)) { extern volatile int g_shadow_test; g_shadow_test = atoi(cur + 11); klog("ctl: done %d %s", ++ndone, cur); continue; }   /* temporary */
        if (!strcmp(cur, "MEMDIFF")) { kmemdiff(); klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strncmp(cur, "CTRACE ", 7)) {     /* CTRACE <n>: log the next n compute-class methods */
            extern volatile LONG g_ctrace; g_ctrace = atoi(cur + 7); klog("ctl: done %d %s", ++ndone, cur); continue;
        }
        if (!strcmp(cur, "MAPDIFF")) { gpu_mapdiff(); klog("ctl: done %d %s", ++ndone, cur); continue; }
        if (!strcmp(cur, "STATS")) { gpu_dump_stats(); klog("ctl: done %d %s", ++ndone, cur); continue; }
        char keys[128]; int ms = 0;
        if (sscanf(cur, "%127s %d", keys, &ms) != 2 || ms <= 0) { klog("ctl: bad command '%s'", cur); continue; }
        hold = 0; memset(hl, 0, sizeof hl);
        static const struct { const char *n; uint64_t m; int ax; double v; } K[] = {
            {"A", BTN_A}, {"B", BTN_B}, {"X", BTN_X}, {"Y", BTN_Y}, {"L", BTN_L}, {"R", BTN_R}, {"ZL", BTN_ZL}, {"ZR", BTN_ZR},
            {"PLUS", BTN_PLUS}, {"MINUS", BTN_MINUS}, {"UP", BTN_UP}, {"DOWN", BTN_DOWN}, {"LEFT", BTN_LEFT}, {"RIGHT", BTN_RIGHT},
            {"LL", 0, 0, -32767}, {"LR", 0, 0, 32767}, {"LU", 0, 1, 32767}, {"LD", 0, 1, -32767},
            {"RL", 0, 2, -32767}, {"RR", 0, 2, 32767}, {"RU", 0, 3, 32767}, {"RD", 0, 3, -32767}, {"NONE", 0, -1, 0}};
        for (char *k = strtok(keys, "+"); k; k = strtok(NULL, "+")) {
            int found = 0;
            for (size_t i = 0; i < sizeof K / sizeof *K; i++)
                if (!strcmp(k, K[i].n)) { found = 1; if (K[i].m) hold |= K[i].m; else if (K[i].ax >= 0) hl[K[i].ax] = K[i].v; }
            if (!found) klog("ctl: unknown key '%s'", k);
        }
        phase = 1; until = now + (ULONGLONG)ms;
    }
    if (phase == 1) {
        *b |= hold;
        if (hl[0]) *lx = hl[0]; if (hl[1]) *ly = hl[1]; if (hl[2]) *rx = hl[2]; if (hl[3]) *ry = hl[3];
    }
}

/* input of player p (0-based); returns 1 when a controller is behind it */
static int read_input(int p, int sdl, uint64_t *buttons, int32_t st[4]) {
    uint64_t b = 0;
    double lx = 0, ly = 0, rx = 0, ry = 0;
    int dev = 0;
    if (sdl) dev = sdl_read(p, &b, &lx, &ly, &rx, &ry);
    else if (g_xget) {
        static ULONGLONG retry[MAX_PLAYERS];      /* XInputGetState on an empty port is slow: retry those every 2 s */
        ULONGLONG now = GetTickCount64();
        struct { DWORD packet; XPadState g; } s;
        if (now >= retry[p] && g_xget((DWORD)p, &s) == 0) {
            dev = 1;
            XPadState x = s.g;
            WORD w = x.buttons;
            if (w & 0x0001) b |= BTN_UP;    if (w & 0x0002) b |= BTN_DOWN;
            if (w & 0x0004) b |= BTN_LEFT;  if (w & 0x0008) b |= BTN_RIGHT;
            if (w & 0x0010) b |= BTN_PLUS;  if (w & 0x0020) b |= BTN_MINUS;
            if (w & 0x0040) b |= BTN_LS;    if (w & 0x0080) b |= BTN_RS;
            if (w & 0x0100) b |= BTN_L;     if (w & 0x0200) b |= BTN_R;
            if (w & 0x1000) b |= BTN_B;     /* bottom */
            if (w & 0x2000) b |= BTN_A;     /* right */
            if (w & 0x4000) b |= BTN_Y;     /* left */
            if (w & 0x8000) b |= BTN_X;     /* top */
            if (x.lt > 30) b |= BTN_ZL;
            if (x.rt > 30) b |= BTN_ZR;
            xstick(x.lx, x.ly, 7849, &lx, &ly);
            xstick(x.rx, x.ry, 8689, &rx, &ry);
        } else if (now >= retry[p]) retry[p] = now + 2000;
    }
    if (p == 0 && game_has_focus()) {
        if (key('Z')) b |= BTN_A;   if (key('X')) b |= BTN_B;   if (key('C')) b |= BTN_X;   if (key('V')) b |= BTN_Y;
        if (key('E')) b |= BTN_L;   if (key('U')) b |= BTN_R;   if (key('Q')) b |= BTN_ZL;  if (key('O')) b |= BTN_ZR;
        if (key('F')) b |= BTN_LS;  if (key('H')) b |= BTN_RS;
        if (key(VK_RETURN) || key(VK_OEM_PLUS) || key(VK_ADD)) b |= BTN_PLUS;
        if (key(VK_OEM_MINUS) || key(VK_SUBTRACT)) b |= BTN_MINUS;
        if (key(VK_UP)) b |= BTN_UP; if (key(VK_DOWN)) b |= BTN_DOWN; if (key(VK_LEFT)) b |= BTN_LEFT; if (key(VK_RIGHT)) b |= BTN_RIGHT;
        double kx = (key('D') - key('A')) * 32767.0, ky = (key('W') - key('S')) * 32767.0;
        if (kx && ky) { kx *= 0.7071; ky *= 0.7071; }
        if (kx || ky) { lx = kx; ly = ky; }
        double jx = (key('L') - key('J')) * 32767.0, jy = (key('I') - key('K')) * 32767.0;
        if (jx && jy) { jx *= 0.7071; jy *= 0.7071; }
        if (jx || jy) { rx = jx; ry = jy; }
    }
    if (p == 0) {   /* SSBU_AUTOPRESS=1 (unattended tests): after 20 s, tap A every 3 s and Plus every 6 s, 150 ms each */
        static int autopress = -1; static ULONGLONG t0;
        if (autopress < 0) { const char *e = getenv("SSBU_AUTOPRESS"); autopress = e && *e == '1'; t0 = GetTickCount64(); }
        if (autopress) {
            ULONGLONG ms = GetTickCount64() - t0;
            if (ms > 20000 && ms % 3000 < 150) b |= (ms / 3000) % 2 ? BTN_PLUS : BTN_A;
        }
    }
    if (p == g_ctl_player) ctl_apply(&b, &lx, &ly, &rx, &ry);
    const double t = 32767.0 * 0.5;  /* stick "direction button" bits, as the system reports them */
    if (lx < -t) b |= BTN_LS_LEFT;  if (lx > t) b |= BTN_LS_RIGHT; if (ly > t) b |= BTN_LS_UP;  if (ly < -t) b |= BTN_LS_DOWN;
    if (rx < -t) b |= BTN_RS_LEFT;  if (rx > t) b |= BTN_RS_RIGHT; if (ry > t) b |= BTN_RS_UP;  if (ry < -t) b |= BTN_RS_DOWN;
    *buttons = b;
    st[0] = clamp_stick(lx); st[1] = clamp_stick(ly); st[2] = clamp_stick(rx); st[3] = clamp_stick(ry);
    return dev;
}

void hid_npad_style_changed(int index);     /* services.c: signals that npad's style set update event */
static void npads_update(void) {
    uint64_t pb[MAX_PLAYERS]; int32_t pst[MAX_PLAYERS][4];
    int sdl = sdl_poll();
    for (int p = 0; p < MAX_PLAYERS; p++) {
        int dev = read_input(p, sdl, &pb[p], pst[p]);
        if (p && !RD32(npad_addr(p) + NP_STYLE_SET) && (dev || g_force_connect[p])) {
            npad_connect_pro(p); hid_npad_style_changed(p);
            klog("hid: player %d connected (Pro Controller)", p + 1);
        }
    }
    uint64_t buttons = pb[0]; int32_t *st = pst[0];
    {   /* JOURNAL: input changes (SSBU_JOURNAL=1), with the scene they happened on */
        static int on = -1; static uint64_t lb; static int ls[4]; static ULONGLONG t0;
        if (on < 0) { on = getenv("SSBU_JOURNAL") != NULL; t0 = GetTickCount64(); }
        int dir[4]; for (int i = 0; i < 4; i++) dir[i] = st[i] > 12000 ? 1 : st[i] < -12000 ? -1 : 0;
        if (on && (buttons != lb || memcmp(dir, ls, sizeof dir))) {
            static const struct { uint64_t m; const char *n; } N[] = {{BTN_A,"A"},{BTN_B,"B"},{BTN_X,"X"},{BTN_Y,"Y"},{BTN_L,"L"},{BTN_R,"R"},{BTN_ZL,"ZL"},{BTN_ZR,"ZR"},
                {BTN_PLUS,"PLUS"},{BTN_MINUS,"MINUS"},{BTN_UP,"UP"},{BTN_DOWN,"DOWN"},{BTN_LEFT,"LEFT"},{BTN_RIGHT,"RIGHT"}};
            char s[160]; int k = 0;
            for (size_t i = 0; i < sizeof N / sizeof *N; i++) if (buttons & N[i].m) k += snprintf(s + k, sizeof s - k, "%s ", N[i].n);
            snprintf(s + k, sizeof s - k, "| L(%d,%d) R(%d,%d)", dir[0], dir[1], dir[2], dir[3]);
            klog("J: t=%llu input %s | scene %s", (unsigned long long)(GetTickCount64() - t0), s, vi_scene());
            lb = buttons; memcpy(ls, dir, sizeof dir);
        }
    }
    for (int i = 0; i < NPAD_COUNT; i++) {
        uint64_t n = npad_addr(i);
        uint32_t style = RD32(n + NP_STYLE_SET);
        if (!style) continue;
        uint8_t used[0x20], empty[0x20];
        memset(used, 0, sizeof used); memset(empty, 0, sizeof empty);
        /* NpadCommonState minus sampling: buttons u64, stick L (x,y), stick R (x,y), attributes, reserved */
        if (i < MAX_PLAYERS) { memcpy(used + 0, &pb[i], 8); memcpy(used + 8, pst[i], 16); }
        uint32_t attr = 1 | 2;                      /* connected, wired */
        memcpy(used + 24, &attr, 4);
        uint8_t state[0x28];
        for (int k = 0; k < 7; k++) {   /* the lifo of the active style gets the input, the others advance empty */
            int active = (style == 1 && k == 0) || (style == 2 && k == 1) || (style == 4 && k == 2);
            memset(state, 0, sizeof state);
            memcpy(state + 8, active ? used : empty, 0x20);
            npad_lifo_write(n + NP_COMMON_LIFOS + (uint64_t)k * COMMON_LIFO_SIZE, COMMON_ENTRY, state, 0x28, 0);
        }
        uint8_t six[0x60];
        memset(six, 0, sizeof six);
        for (int k = 0; k < 6; k++)
            npad_lifo_write(n + NP_SIXAXIS_LIFOS + (uint64_t)k * SIXAXIS_LIFO_SIZE, SIXAXIS_ENTRY, six, 0x60, 8);
        uint8_t gc[0x10];
        memset(gc, 0, sizeof gc);
        npad_lifo_write(n + NP_GC_TRIGGER, GC_LIFO_ENTRY, gc, 0x10, 0);
    }
}

static DWORD WINAPI hid_thread(LPVOID p) {
    t_hid_thread = 1;
    LARGE_INTEGER f, t0, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    for (uint64_t n = 1;; n++) {
        for (size_t i = 0; i < sizeof k_sections / sizeof *k_sections; i++) lifo_write(&k_sections[i], g_sample);
        npads_update();
        g_sample++;
        int64_t due = t0.QuadPart + (int64_t)(n * f.QuadPart / 60);
        for (;;) { QueryPerformanceCounter(&t); if (t.QuadPart >= due) break;
                   int64_t ms = (due - t.QuadPart) * 1000 / f.QuadPart; Sleep(ms > 1 ? (DWORD)(ms - 1) : 0); }
    }
}

/* npad id (0..7 = player, 0x10 = other, 0x20 = handheld) -> shared memory index */
int hid_npad_index(uint32_t id) { return id < 8 ? (int)id : id == 0x20 ? 8 : id == 0x10 ? 9 : -1; }
uint32_t hid_npad_style(uint32_t id) {
    int i = hid_npad_index(id);
    return g_base && i >= 0 ? RD32(npad_addr(i) + NP_STYLE_SET) : 0;
}

/* called by svcMapSharedMemory when the game maps the hid block */
void hid_shmem_mapped(uint64_t guest_addr) {
    g_base = guest_addr;
    HMODULE x = LoadLibraryA("xinput1_4.dll");
    if (!x) x = LoadLibraryA("xinput9_1_0.dll");
    if (x) g_xget = (XInputGetStateFn)GetProcAddress(x, "XInputGetState");
    /* fill a full ring right away so the very first read already sees 17 samples */
    for (int i = 0; i < LIFO_ENTRIES; i++, g_sample++)
        for (size_t k = 0; k < sizeof k_sections / sizeof *k_sections; k++) lifo_write(&k_sections[k], g_sample);
    npad_connect_pro(0);
    for (int i = 0; i < LIFO_ENTRIES; i++) npads_update();
    CreateThread(NULL, 0, hid_thread, NULL, 0, NULL);
    klog("hid: shared memory at %#llx; player 1 = Pro Controller (first controller + keyboard%s), players 2-4 on their controllers", (unsigned long long)guest_addr,
         g_xget ? "" : ", XInput unavailable");
}
