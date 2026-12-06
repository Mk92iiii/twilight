/* services2.c - more HLE services: settings (language codes), nfp (amiibo, no NFC reader), hwopus (Opus decoding).
 *
 * Opus: the decoder returns silence of the right length for now (consumed bytes and sample count follow the packet
 * header and TOC byte); real decoding comes with the audio work. */
#include <string.h>
#include <stdlib.h>
#include "services.h"

#define DEF(var, nm, ...) static ServiceDef var = {nm, NULL, {__VA_ARGS__, {0, NULL}}}
#define OPENS(fn, child) static uint32_t fn(Service *s, IpcReq *r) { out_obj(r, service_new(child.name, &child)); return 0; }
static uint32_t ok(Service *s, IpcReq *r) { return 0; }

/* ---------------------------------------------------------------- set (ISettingsServer) */
static const char *k_langs[] = {"ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW",
                                "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant"};
#define NLANG ((int)(sizeof k_langs / sizeof *k_langs))
static uint64_t lang_code(int i) { uint64_t v = 0; if (i >= 0 && i < NLANG) memcpy(&v, k_langs[i], strlen(k_langs[i])); return v; }
/* system language: SSBU_LANG (a code of k_langs, e.g. "fr", "fr-CA", "en-US", "ja"), set by the launcher; French by default */
uint64_t sys_language_code(void) {
    const char *e = getenv("SSBU_LANG");
    for (int i = 0; e && i < NLANG; i++) if (!strcmp(e, k_langs[i])) return lang_code(i);
    return lang_code(2);   /* "fr" */
}
static uint32_t set_get_language(Service *s, IpcReq *r) { ROUT(uint64_t, 0, sys_language_code()); return 0; }
static uint32_t set_make_language(Service *s, IpcReq *r) { ROUT(uint64_t, 0, lang_code(RIN(int32_t, 0))); return 0; }
static uint32_t set_list(IpcReq *r, IpcBuf *b, int max) {
    int n = 0;
    if (b && b->addr) for (; n < max && (uint64_t)(n + 1) * 8 <= b->size; n++) { uint64_t v = lang_code(n); memcpy(g_mem + b->addr + n * 8, &v, 8); }
    ROUT(int32_t, 0, n);
    return 0;
}
static uint32_t set_codes(Service *s, IpcReq *r) { return set_list(r, r->nc ? &r->c[0] : NULL, 15); }   /* 1: C buffer, first 15 */
static uint32_t set_codes2(Service *s, IpcReq *r) { return set_list(r, r->nb ? &r->b[0] : NULL, NLANG); }   /* 5: B buffer */
static uint32_t set_count(Service *s, IpcReq *r) { ROUT(int32_t, 0, 15); return 0; }
static uint32_t set_count2(Service *s, IpcReq *r) { ROUT(int32_t, 0, NLANG); return 0; }
static uint32_t set_region(Service *s, IpcReq *r) {   /* region matching the language: 0 Japan, 1 USA, 2 Europe */
    uint64_t l = sys_language_code(); char c[9] = {0}; memcpy(c, &l, 8);
    int reg = !strcmp(c, "ja") ? 0 : (!strcmp(c, "en-US") || !strcmp(c, "fr-CA") || !strcmp(c, "es-419")) ? 1 : 2;
    ROUT(int32_t, 0, reg); return 0;
}
DEF(set_def, "set", {0, set_get_language}, {1, set_codes}, {2, set_make_language}, {3, set_count}, {4, set_region},
    {5, set_codes2}, {6, set_count2});

/* ---------------------------------------------------------------- nfp:user (amiibo): no NFC device present */
static uint32_t nfp_list_devices(Service *s, IpcReq *r) { ROUT(int32_t, 0, 0); return 0; }
static uint32_t nfp_state(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 1); return 0; }          /* initialized */
static uint32_t nfp_device_state(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }   /* initialized, no tag */
static uint32_t nfp_npad_id(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
static uint32_t nfp_event(Service *s, IpcReq *r) { out_copy(r, event_create("nfp event", 0)); return 0; }
static uint32_t nfp_no_device(Service *s, IpcReq *r) { return 0x1173; }   /* NFC: device not found */
DEF(nfp_user, "nfp:IUser", {0, ok}, {1, ok}, {2, nfp_list_devices}, {3, nfp_no_device}, {4, ok}, {5, nfp_no_device},
    {6, ok}, {7, nfp_no_device}, {8, nfp_no_device}, {9, nfp_no_device}, {10, nfp_no_device}, {11, nfp_no_device},
    {12, nfp_no_device}, {13, nfp_no_device}, {14, nfp_no_device}, {15, nfp_no_device}, {16, nfp_no_device},
    {17, nfp_event}, {18, nfp_event}, {19, nfp_state}, {20, nfp_device_state}, {21, nfp_npad_id},
    {22, nfp_no_device}, {23, nfp_event}, {24, nfp_no_device});
OPENS(nfp_create_user, nfp_user)
DEF(nfp_user_mgr, "nfp:user", {0, nfp_create_user});

/* ---------------------------------------------------------------- hwopus */
typedef struct OpusState { uint32_t rate, channels; void *dec; int16_t *pcm; } OpusState;   /* pcm: 5760 x 8 samples */
void *opus_dec_new(int channels);
void opus_dec_reset(void *d);
int opus_dec_decode(void *d, const uint8_t *data, int len, int16_t *out, int max_samples);
/* samples per channel at 48 kHz in an Opus packet (RFC 6716 section 3.1) */
static uint32_t opus_samples48(const uint8_t *p, uint32_t len) {
    if (!len) return 0;
    uint32_t cfg = p[0] >> 3, frames;
    static const uint32_t silk[4] = {480, 960, 1920, 2880}, hyb[2] = {480, 960}, celt[4] = {120, 240, 480, 960};
    uint32_t dur = cfg < 12 ? silk[cfg & 3] : cfg < 16 ? hyb[cfg & 1] : celt[cfg & 3];
    switch (p[0] & 3) { case 0: frames = 1; break; case 1: case 2: frames = 2; break; default: frames = len > 1 ? p[1] & 0x3F : 0; }
    return frames * dur;
}
/* DecodeInterleaved*: input = {u32 big-endian size, u32 final range} + Opus packet; output = interleaved PCM16 at the
   decoder's sample rate (decoded at 48 kHz, then resampled by picking samples when the game asked for less) */
static uint32_t opus_decode(Service *s, IpcReq *r) {
    OpusState *st = s->state;
    IpcBuf *in = r->na ? &r->a[0] : (r->nx ? &r->x[0] : NULL), *out = r->nb ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    uint32_t consumed = 0, samples = 0;
    if (st && r->cmd == 6 && RIN(uint8_t, 0)) opus_dec_reset(st->dec);   /* ...AndReset */
    if (in && in->size >= 8) {
        const uint8_t *h = g_mem + in->addr;
        uint32_t size = (uint32_t)h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3];   /* big-endian packet size */
        if (size > in->size - 8) size = (uint32_t)(in->size - 8);
        consumed = 8 + size;
        uint32_t rate = st && st->rate ? st->rate : 48000, ch = st && st->channels ? st->channels : 2;
        uint32_t n48 = opus_samples48(h + 8, size);
        int got = 0;
        if (st && !st->pcm) st->pcm = malloc(5760 * 8 * 2);
        int16_t *pcm = st && st->pcm ? st->pcm : NULL;
        if (!pcm) { ROUT(uint32_t, 0, consumed); ROUT(uint32_t, 4, 0); return 0; }
        if (st && !st->dec) st->dec = opus_dec_new((int)ch);
        if (st && st->dec && ch <= 8) got = opus_dec_decode(st->dec, h + 8, (int)size, pcm, 5760);
        { static volatile LONG np; static int peak; LONG k = InterlockedIncrement(&np);   /* proof of life */
          for (int i = 0; i < got * (int)ch; i++) { int v = pcm[i] < 0 ? -pcm[i] : pcm[i]; if (v > peak) peak = v; }
          if (k == 1 || k == 500 || k == 5000) klog("opus: %ld packets decoded (%u Hz, %u channels), peak level so far %d", k, rate, ch, peak); }
        if (got <= 0) { got = (int)n48; memset(pcm, 0, (size_t)got * ch * 2); }
        samples = (uint32_t)((uint64_t)got * rate / 48000);
        if (out && out->addr) {
            uint64_t cap = out->size / (ch * 2);
            if (samples > cap) samples = (uint32_t)cap;
            int16_t *o = (int16_t *)(g_mem + out->addr);
            for (uint32_t i = 0; i < samples; i++) {
                uint32_t si = (uint32_t)((uint64_t)i * 48000 / rate);
                memcpy(o + (size_t)i * ch, pcm + (size_t)si * ch, ch * 2);
            }
        }
    }
    ROUT(uint32_t, 0, consumed); ROUT(uint32_t, 4, samples);
    if (r->cmd == 4 || r->cmd == 6 || r->cmd == 7) ROUT(uint64_t, 8, 0);   /* performance time */
    return 0;
}
DEF(opus_decoder, "hwopus:IHardwareOpusDecoder", {0, opus_decode}, {1, ok}, {2, opus_decode}, {3, ok}, {4, opus_decode},
    {5, opus_decode}, {6, opus_decode}, {7, opus_decode});
static uint32_t opus_open(Service *s, IpcReq *r) {   /* 0 / 4: (sample rate, channel count, work size) + transfer memory */
    Service *d = service_new(opus_decoder.name, &opus_decoder);
    OpusState *st = calloc(1, sizeof *st);
    st->rate = RIN(uint32_t, 0); st->channels = RIN(uint32_t, 4);
    d->state = st;
    out_obj(r, d);
    return 0;
}
static uint32_t opus_work_size(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0x4000 + RIN(uint32_t, 4) * 0x4000); return 0; }
DEF(hwopus_def, "hwopus", {0, opus_open}, {1, opus_work_size}, {2, opus_open}, {3, opus_work_size}, {4, opus_open},
    {5, opus_work_size});

void services2_register(void) {
    service_register(&set_def);
    service_register(&nfp_user_mgr);
    service_register(&hwopus_def);
}
