/* audio.c - audout:u. Buffers appended by the game are played in real time (released after samples / 48 kHz,
 * which paces the game's audio thread) and their PCM goes to the PC's sound card through waveOut. */
#include <string.h>
#include <stdlib.h>
#include "services.h"
#include <mmsystem.h>

/* ---- host output: waveOut, 48 kHz stereo PCM16, a ring of buffers; when the device falls behind by more than
   ~200 ms, new audio is dropped instead of queued (no growing latency). SSBU_AUDIO=0 mutes. */
#define WO_N 48
static HWAVEOUT g_wo; static WAVEHDR g_wh[WO_N]; static uint8_t *g_wbuf[WO_N]; static uint32_t g_wcap[WO_N]; static int g_wnext;
static int g_wo_state;   /* 0 untried, 1 open, -1 off */
static CRITICAL_SECTION g_wo_cs;
static long g_wo_bufs, g_wo_drop, g_wo_under, g_wo_maxq; static unsigned long long g_wo_bytes, g_wo_dropbytes;   /* diagnostics (logged every 1000 buffers) */
static void wo_play(const uint8_t *pcm, uint32_t bytes) {
    static FILE *dump; static int dump_init;              /* SSBU_AUDIO_DUMP=<file>: raw 48 kHz stereo PCM16 copy */
    if (!dump_init) { dump_init = 1; const char *d = getenv("SSBU_AUDIO_DUMP"); if (d) dump = fopen(d, "wb"); }
    if (dump && bytes) { fwrite(pcm, 1, bytes, dump); fflush(dump); }
    if (g_wo_state < 0 || !bytes) return;
    if (!g_wo_state) {
        const char *e = getenv("SSBU_AUDIO");
        if (e && *e == '0') { g_wo_state = -1; klog("audout: muted (SSBU_AUDIO=0)"); return; }
        InitializeCriticalSection(&g_wo_cs);
        WAVEFORMATEX f = {WAVE_FORMAT_PCM, 2, 48000, 48000 * 4, 4, 16, 0};
        MMRESULT r = waveOutOpen(&g_wo, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL);
        g_wo_state = r == MMSYSERR_NOERROR ? 1 : -1;
        klog("audout: sound output %s", g_wo_state > 0 ? "open (waveOut 48 kHz stereo)" : "unavailable");
        if (g_wo_state < 0) return;
    }
    EnterCriticalSection(&g_wo_cs);
    uint32_t queued = 0;
    for (int i = 0; i < WO_N; i++) if ((g_wh[i].dwFlags & WHDR_PREPARED) && !(g_wh[i].dwFlags & WHDR_DONE)) queued += g_wh[i].dwBufferLength;
    WAVEHDR *h = &g_wh[g_wnext];
    g_wo_bufs++; g_wo_bytes += bytes; if (queued / 4 * 1000 / 48000 > (uint32_t)g_wo_maxq) g_wo_maxq = (long)(queued / 4 * 1000 / 48000);
    if (!queued && g_wo_bufs > 5) g_wo_under++;            /* the device had nothing left to play: an audible gap */
    if (g_wo_bufs % 1000 == 0) klog("audout: %ld buffers, %.1f s of audio, device starved %ld times, %ld buffers dropped (%.2f s), max queue %ld ms",
                                    g_wo_bufs, g_wo_bytes / 192000.0, g_wo_under, g_wo_drop, g_wo_dropbytes / 192000.0, g_wo_maxq);
    if (!(queued < 48000 * 4 / 5 && (!(h->dwFlags & WHDR_PREPARED) || (h->dwFlags & WHDR_DONE)))) { g_wo_drop++; g_wo_dropbytes += bytes; }
    if (queued < 48000 * 4 / 5 && (!(h->dwFlags & WHDR_PREPARED) || (h->dwFlags & WHDR_DONE))) {
        if (h->dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(g_wo, h, sizeof *h);
        if (g_wcap[g_wnext] < bytes) { g_wbuf[g_wnext] = realloc(g_wbuf[g_wnext], bytes); g_wcap[g_wnext] = bytes; }
        memcpy(g_wbuf[g_wnext], pcm, bytes);
        memset(h, 0, sizeof *h); h->lpData = (LPSTR)g_wbuf[g_wnext]; h->dwBufferLength = bytes;
        waveOutPrepareHeader(g_wo, h, sizeof *h); waveOutWrite(g_wo, h, sizeof *h);
        g_wnext = (g_wnext + 1) % WO_N;
    }
    LeaveCriticalSection(&g_wo_cs);
}

#define DEF(var, nm, ...) static ServiceDef var = {nm, NULL, {__VA_ARGS__, {0, NULL}}}
static uint32_t ok(Service *s, IpcReq *r) { return 0; }

#define RATE 48000
#define MAXQ 64
typedef struct AudOut {
    CRITICAL_SECTION cs;
    uint64_t queued[MAXQ]; uint64_t queued_dur_ticks[MAXQ]; int nq;   /* tags waiting to be played */
    uint64_t released[MAXQ]; int nr;                                 /* tags already played */
    uint64_t play_end;                                                /* tick when the current buffer finishes */
    uint32_t event;
    int started;
    uint64_t played_samples;
} AudOut;

static AudOut *g_outs[16]; static int g_nouts;

static DWORD WINAPI audio_clock(LPVOID p) {
    for (;;) {
        Sleep(2);
        uint64_t now = ticks_now();
        for (int i = 0; i < g_nouts; i++) {
            AudOut *a = g_outs[i]; int signal = 0;
            EnterCriticalSection(&a->cs);
            while (a->started && a->nq && now >= a->play_end) {
                uint64_t tag = a->queued[0], dur = a->queued_dur_ticks[0];
                memmove(a->queued, a->queued + 1, sizeof(uint64_t) * (a->nq - 1));
                memmove(a->queued_dur_ticks, a->queued_dur_ticks + 1, sizeof(uint64_t) * (a->nq - 1));
                a->nq--;
                if (a->nr < MAXQ) a->released[a->nr++] = tag;
                a->played_samples += dur * RATE / 19200000ULL;
                a->play_end = (a->play_end > now ? a->play_end : now) + (a->nq ? a->queued_dur_ticks[0] : 0);
                signal = 1;
            }
            LeaveCriticalSection(&a->cs);
            if (signal) event_signal(a->event);
        }
    }
}

static uint32_t ao_state(Service *s, IpcReq *r) { ROUT(uint32_t, 0, ((AudOut *)s->state)->started ? 0 : 1); return 0; }
static uint32_t ao_start(Service *s, IpcReq *r) {
    AudOut *a = s->state; EnterCriticalSection(&a->cs);
    if (!a->started) { a->started = 1; a->play_end = ticks_now() + (a->nq ? a->queued_dur_ticks[0] : 0); }
    LeaveCriticalSection(&a->cs); return 0;
}
static uint32_t ao_stop(Service *s, IpcReq *r) { ((AudOut *)s->state)->started = 0; return 0; }
static uint32_t ao_append(Service *s, IpcReq *r) {
    AudOut *a = s->state;
    uint64_t tag = RIN(uint64_t, 0);
    IpcBuf *b = (r->na && r->a[0].size) ? &r->a[0] : (r->nx ? &r->x[0] : NULL);
    uint64_t size = b ? RD64(b->addr + 0x18) : 0;                  /* AudioOutBuffer {next, data, capacity, size, offset} */
    if (b && size && size < (16u << 20)) { uint64_t data = RD64(b->addr + 8), off = RD64(b->addr + 0x20); wo_play(g_mem + data + off, (uint32_t)size); }
    uint64_t samples = size / 4;                                    /* 2 channels x 16-bit */
    uint64_t dur = samples * 19200000ULL / RATE;
    EnterCriticalSection(&a->cs);
    if (a->nq < MAXQ) {
        if (!a->nq && a->started) a->play_end = ticks_now() + dur;
        a->queued[a->nq] = tag; a->queued_dur_ticks[a->nq] = dur; a->nq++;
    }
    LeaveCriticalSection(&a->cs);
    return 0;
}
static uint32_t ao_event(Service *s, IpcReq *r) { out_copy(r, ((AudOut *)s->state)->event); return 0; }
static uint32_t ao_released(Service *s, IpcReq *r) {
    AudOut *a = s->state;
    IpcBuf *o = (r->nb && r->b[0].size) ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    uint32_t n = 0;
    EnterCriticalSection(&a->cs);
    uint32_t cap = o ? (uint32_t)(o->size / 8) : 0;
    while (n < cap && n < (uint32_t)a->nr) { WR64(o->addr + 8 * n, a->released[n]); n++; }
    memmove(a->released, a->released + n, sizeof(uint64_t) * (a->nr - n)); a->nr -= n;
    if (o && n < cap) WR64(o->addr + 8 * n, 0);
    LeaveCriticalSection(&a->cs);
    ROUT(uint32_t, 0, n); return 0;
}
static uint32_t ao_contains(Service *s, IpcReq *r) {
    AudOut *a = s->state; uint64_t tag = RIN(uint64_t, 0); uint8_t found = 0;
    EnterCriticalSection(&a->cs); for (int i = 0; i < a->nq; i++) if (a->queued[i] == tag) found = 1; LeaveCriticalSection(&a->cs);
    ROUT(uint8_t, 0, found); return 0;
}
static uint32_t ao_count(Service *s, IpcReq *r) { ROUT(uint32_t, 0, (uint32_t)((AudOut *)s->state)->nq); return 0; }
static uint32_t ao_played(Service *s, IpcReq *r) { ROUT(uint64_t, 0, ((AudOut *)s->state)->played_samples); return 0; }
static uint32_t ao_flush(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 1); return 0; }
DEF(audout_obj, "audout:IAudioOut", {0, ao_state}, {1, ao_start}, {2, ao_stop}, {3, ao_append}, {4, ao_event},
    {5, ao_released}, {6, ao_contains}, {7, ao_append}, {8, ao_released}, {9, ao_count}, {10, ao_played},
    {11, ao_flush}, {12, ok}, {13, ok});

static uint32_t aou_list(Service *s, IpcReq *r) {
    IpcBuf *o = (r->nb && r->b[0].size) ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    if (o && o->size >= 0x100) { memset(g_mem + o->addr, 0, 0x100); memcpy(g_mem + o->addr, "DeviceOut", 9); }
    ROUT(uint32_t, 0, 1); return 0;
}
static uint32_t aou_open(Service *s, IpcReq *r) {
    AudOut *a = calloc(1, sizeof *a); InitializeCriticalSection(&a->cs);
    a->event = event_create("audout buffer released", 0);
    if (g_nouts < 16) g_outs[g_nouts++] = a;
    static int clock; if (!clock) { clock = 1; CreateThread(NULL, 0, audio_clock, NULL, 0, NULL); }
    Service *o = service_new(audout_obj.name, &audout_obj); o->state = a; out_obj(r, o);
    IpcBuf *nb = (r->nb && r->b[0].size) ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    if (nb && nb->size >= 0x100) { memset(g_mem + nb->addr, 0, 0x100); memcpy(g_mem + nb->addr, "DeviceOut", 9); }
    ROUT(uint32_t, 0, RATE); ROUT(uint32_t, 4, 2); ROUT(uint32_t, 8, 2 /* PCM16 */); ROUT(uint32_t, 12, 1 /* stopped */);
    klog("audout: opened (48 kHz stereo PCM16)");
    return 0;
}
DEF(audout_u_def, "audout:u", {0, aou_list}, {1, aou_open}, {2, aou_list}, {3, aou_open});


/* ================================================================ audren:u (audio renderer, silent) */
typedef struct Renderer {
    uint32_t sample_rate, sample_count, mix_buffers, voices, sinks, effects, revision;
    uint32_t event; int started;
} Renderer;
static Renderer *g_rends[8]; static int g_nrends;

static DWORD WINAPI renderer_clock(LPVOID p) {
    /* the audio DSP runs one frame every 5 ms; its system event wakes the game's audio thread */
    timeBeginPeriod(1);
    for (;;) { Sleep(5); for (int i = 0; i < g_nrends; i++) if (g_rends[i]->started) event_signal(g_rends[i]->event); }
}

static uint32_t ar_rate(Service *s, IpcReq *r) { ROUT(uint32_t, 0, ((Renderer *)s->state)->sample_rate); return 0; }
static uint32_t ar_count(Service *s, IpcReq *r) { ROUT(uint32_t, 0, ((Renderer *)s->state)->sample_count); return 0; }
static uint32_t ar_mix(Service *s, IpcReq *r) { ROUT(uint32_t, 0, ((Renderer *)s->state)->mix_buffers); return 0; }
static uint32_t ar_state(Service *s, IpcReq *r) { ROUT(uint32_t, 0, ((Renderer *)s->state)->started ? 0 : 1); return 0; }
static uint32_t ar_start(Service *s, IpcReq *r) { ((Renderer *)s->state)->started = 1; return 0; }
static uint32_t ar_stop(Service *s, IpcReq *r) { ((Renderer *)s->state)->started = 0; return 0; }
static uint32_t ar_event(Service *s, IpcReq *r) { out_copy(r, ((Renderer *)s->state)->event); return 0; }
static uint32_t ar_time_limit(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 100); return 0; }

static uint32_t ar_update(Service *s, IpcReq *r) {
    Renderer *R = s->state;
    IpcBuf *in = (r->na && r->a[0].size) ? &r->a[0] : (r->nx ? &r->x[0] : NULL);
    IpcBuf *out = (r->nb && r->b[0].size) ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    if (!in || !out) return 0;
    uint8_t *ip = g_mem + in->addr, *op = g_mem + out->addr;
    uint32_t *ih = (uint32_t *)ip;
    /* input header: revision, behavior, mempools, voices, voice resources, effects, mixes, sinks, perf, splitter, render info */
    uint32_t in_behavior = ih[1], in_pools = ih[2];
    uint32_t npools = in_pools / 0x20;
    memset(op, 0, out->size);
    uint32_t *oh = (uint32_t *)op;
    uint32_t behavior = 0xB0, pools = npools * 0x10, voices = R->voices * 0x10, effects = R->effects * 0x10;
    uint32_t sinks = R->sinks * 0x20, perf = 0x10, render_info = 0x10;
    oh[0] = ih[0]; oh[1] = behavior; oh[2] = pools; oh[3] = voices; oh[4] = 0; oh[5] = effects; oh[6] = 0;
    oh[7] = sinks; oh[8] = perf; oh[9] = 0; oh[10] = render_info;
    oh[15] = 0x40 + behavior + pools + voices + effects + sinks + perf + render_info;
    /* memory pools: acknowledge attach / detach requests */
    uint8_t *pin = ip + 0x40 + in_behavior, *pout = op + 0x40 + behavior;
    for (uint32_t i = 0; i < npools; i++) {
        uint32_t st = *(uint32_t *)(pin + i * 0x20 + 0x10);
        uint32_t o = st == 4 ? 5 : st == 2 ? 3 : st;      /* RequestAttach -> Attached, RequestDetach -> Detached */
        *(uint32_t *)(pout + i * 0x10) = o;
    }
    static int logged; if (!logged) { logged = 1;
        klog("audren: first RequestUpdate rev %c%c%c%c, %u pools, %u voices, %u effects, %u sinks -> %u bytes",
             ip[0], ip[1], ip[2], ip[3], npools, R->voices, R->effects, R->sinks, oh[15]); }
    return 0;
}
DEF(audren_obj, "audren:IAudioRenderer", {0, ar_rate}, {1, ar_count}, {2, ar_mix}, {3, ar_state}, {4, ar_update},
    {5, ar_start}, {6, ar_stop}, {7, ar_event}, {8, ok}, {9, ar_time_limit}, {10, ar_update}, {11, ok});

/* IAudioDevice */
static uint32_t ad_list(Service *s, IpcReq *r) {
    IpcBuf *o = (r->nb && r->b[0].size) ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    if (o && o->size >= 0x100) { memset(g_mem + o->addr, 0, 0x100); memcpy(g_mem + o->addr, "AudioTvOutput", 13); }
    ROUT(uint32_t, 0, 1); return 0;
}
static uint32_t ad_active(Service *s, IpcReq *r) {
    IpcBuf *o = (r->nb && r->b[0].size) ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    if (o && o->size >= 13) { memset(g_mem + o->addr, 0, o->size < 0x100 ? o->size : 0x100); memcpy(g_mem + o->addr, "AudioTvOutput", 13); }
    return 0;
}
static uint32_t ad_event(Service *s, IpcReq *r) { out_copy(r, event_create("audio device", 0)); return 0; }
static uint32_t ad_channels(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 2); return 0; }
static uint32_t ad_volume(Service *s, IpcReq *r) { ROUT(float, 0, 1.0f); return 0; }
DEF(audio_device, "audren:IAudioDevice", {0, ad_list}, {1, ok}, {2, ad_volume}, {3, ad_active}, {4, ad_event},
    {5, ad_channels}, {6, ad_list}, {7, ok}, {8, ad_volume}, {10, ad_active}, {11, ad_event}, {12, ad_event}, {13, ok});

static uint32_t aru_open(Service *s, IpcReq *r) {
    Renderer *R = calloc(1, sizeof *R);
    R->sample_rate = RIN(uint32_t, 0); R->sample_count = RIN(uint32_t, 4); R->mix_buffers = RIN(uint32_t, 8);
    R->voices = RIN(uint32_t, 0x10); R->sinks = RIN(uint32_t, 0x14); R->effects = RIN(uint32_t, 0x18);
    R->revision = RIN(uint32_t, 0x30);
    R->event = event_create("audio renderer frame", 0);
    if (g_nrends < 8) g_rends[g_nrends++] = R;
    static int clock; if (!clock) { clock = 1; CreateThread(NULL, 0, renderer_clock, NULL, 0, NULL); }
    klog("audren: OpenAudioRenderer %u Hz, %u samples/frame, %u mix buffers, %u voices, %u sinks, %u effects",
         R->sample_rate, R->sample_count, R->mix_buffers, R->voices, R->sinks, R->effects);
    Service *o = service_new(audren_obj.name, &audren_obj); o->state = R; out_obj(r, o); return 0;
}
static uint32_t aru_work_size(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 0x800000); return 0; }
static uint32_t aru_device(Service *s, IpcReq *r) { out_obj(r, service_new(audio_device.name, &audio_device)); return 0; }
DEF(audren_u_def, "audren:u", {0, aru_open}, {1, aru_work_size}, {2, aru_device}, {3, aru_open}, {4, aru_device});

void audio_register(void) { service_register(&audout_u_def); service_register(&audren_u_def); }
