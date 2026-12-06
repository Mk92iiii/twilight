/* services.c - HLE service implementations (grown as the boot trace asks for them). */
#include <string.h>
#include <stdlib.h>
#include "services.h"

#define DEF(var, nm, ...) static ServiceDef var = {nm, NULL, {__VA_ARGS__, {0, NULL}}}
#define OPENS(fn, child) static uint32_t fn(Service *s, IpcReq *r) { out_obj(r, service_new(child.name, &child)); return 0; }
static uint32_t ok(Service *s, IpcReq *r) { return 0; }

/* ---------------------------------------------------------------- lm (logging) */
static uint32_t lm_log(Service *s, IpcReq *r) {
    /* ILogger::Log: X buffer holds a packet: header (0x18 bytes) then TLV fields; print the text fields */
    if (!r->nx || !r->x[0].size) return 0;
    uint8_t *p = g_mem + r->x[0].addr; uint64_t n = r->x[0].size;
    char text[512]; int t = 0;
    for (uint64_t i = 0x18; i + 2 <= n && t < 500;) {
        uint8_t id = p[i], len = p[i + 1]; i += 2;
        if (i + len > n) break;
        if (id == 2 || id == 4 || id == 6) { /* message / function / file */
            int m = len < 500 - t ? len : 500 - t; memcpy(text + t, p + i, m); t += m; text[t++] = ' '; }
        i += len;
    }
    text[t] = 0;
    if (t) klog("guest log: %s", text);
    return 0;
}
DEF(lm_logger, "lm:ILogger", {0, lm_log}, {1, ok});
OPENS(lm_open_logger, lm_logger)
DEF(lm_def, "lm", {0, lm_open_logger});

/* ---------------------------------------------------------------- apm (performance) */
static uint32_t apm_get_perf(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
static uint32_t apm_get_mode(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 1); return 0; }   /* 1 = docked */
DEF(apm_session, "apm:ISession", {0, ok}, {1, apm_get_perf}, {2, ok});
OPENS(apm_open_session, apm_session)
DEF(apm_def, "apm", {0, apm_open_session}, {1, apm_get_mode}, {6, ok});

/* ---------------------------------------------------------------- appletOE */
typedef struct { uint32_t msg_event; int sent_focus; } CommonState;
/* applet message queue: one FocusStateChanged message at boot; the event is signalled only while a
 * message is pending (the app waits on it, then calls ReceiveMessage until "no message") */
static uint32_t g_msg_event; static int g_msg_pending = 1;
static uint32_t cs_event(Service *s, IpcReq *r) {
    if (!g_msg_event) g_msg_event = event_create("applet message", g_msg_pending);
    out_copy(r, g_msg_event); return 0;
}
static uint32_t cs_receive(Service *s, IpcReq *r) {
    if (g_msg_pending) {
        g_msg_pending = 0;
        if (g_msg_event) { KObject *o = handle_get(g_msg_event); if (o && o->type == OBJ_EVENT) ResetEvent(o->event->ev); }
        ROUT(uint32_t, 0, 0xF); return 0;   /* FocusStateChanged */
    }
    return 0x680; /* applet: no message available */
}
static uint32_t cs_op_mode(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 1); return 0; }          /* console (docked) */
static uint32_t cs_perf_mode(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 1); return 0; }
static uint32_t cs_focus(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 1); return 0; }            /* InFocus */
static uint32_t cs_boot_mode(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 0); return 0; }
static uint32_t cs_default_disp_res(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 1920); ROUT(uint32_t, 4, 1080); return 0; }
static uint32_t cs_default_disp_res_ev(Service *s, IpcReq *r) {
    static uint32_t ev; if (!ev) ev = event_create("display res change", 0); out_copy(r, ev); return 0; }
DEF(ae_common, "am:ICommonStateGetter", {0, cs_event}, {1, cs_receive}, {5, cs_op_mode}, {6, cs_perf_mode},
    {8, cs_boot_mode}, {9, cs_focus}, {60, cs_default_disp_res}, {61, cs_default_disp_res_ev});

static uint32_t sc_launchable_event(Service *s, IpcReq *r) {
    static uint32_t ev; if (!ev) ev = event_create("launchable", 1); out_copy(r, ev); return 0; }
static uint32_t sc_accum_event(Service *s, IpcReq *r) {
    static uint32_t ev; if (!ev) ev = event_create("accumulated suspended tick", 0); out_copy(r, ev); return 0; }
static uint32_t sc_create_layer(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 1); return 0; }    /* managed layer id */
DEF(ae_self, "am:ISelfController", {0, ok}, {1, ok}, {2, ok}, {3, ok}, {9, sc_launchable_event}, {10, ok},
    {11, ok}, {12, ok}, {13, ok}, {14, ok}, {16, ok}, {19, ok}, {40, sc_create_layer}, {50, ok}, {62, ok},
    {68, ok}, {91, sc_accum_event});

static uint32_t wc_aruid(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 0x51); return 0; }
DEF(ae_window, "am:IWindowController", {1, wc_aruid}, {10, ok});
DEF(ae_audio, "am:IAudioController", {0, ok}, {1, ok}, {2, ok}, {3, ok}, {4, ok});
DEF(ae_display, "am:IDisplayController", {0, ok});
DEF(ae_debug, "am:IDebugFunctions", {0, ok});

static uint32_t storage_size(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 0); return 0; }

/* ---- am IStorage / IStorageAccessor: a blob of bytes handed to the app */
typedef struct { uint8_t *data; uint64_t size; } Blob;
static uint32_t acc_size(Service *s, IpcReq *r) { ROUT(uint64_t, 0, ((Blob *)s->state)->size); return 0; }
static uint32_t acc_read(Service *s, IpcReq *r) {
    Blob *b = s->state; uint64_t off = RIN(uint64_t, 0);
    if (!r->nc && !r->nb) return 0;
    IpcBuf *o = (r->nb && r->b[0].size) || !r->nc ? &r->b[0] : &r->c[0];
    uint64_t n = o->size; if (off > b->size) return 0x2A0A; if (n > b->size - off) n = b->size - off;
    memcpy(g_mem + o->addr, b->data + off, n); return 0;
}
static uint32_t acc_write(Service *s, IpcReq *r) {
    Blob *b = s->state; uint64_t off = RIN(uint64_t, 0);
    if (!r->na && !r->nx) return 0;
    IpcBuf *i = (r->na && r->a[0].size) || !r->nx ? &r->a[0] : &r->x[0];
    uint64_t n = i->size; if (off > b->size) return 0x2A0A; if (n > b->size - off) n = b->size - off;
    memcpy(b->data + off, g_mem + i->addr, n); return 0;
}
static ServiceDef am_storage_accessor = {"am:IStorageAccessor", NULL, {{0, acc_size}, {10, acc_write}, {11, acc_read}, {0, NULL}}};
static uint32_t storage_open(Service *s, IpcReq *r) {
    Service *a = service_new(am_storage_accessor.name, &am_storage_accessor); a->state = s->state; out_obj(r, a); return 0; }
static ServiceDef am_storage = {"am:IStorage", NULL, {{0, storage_open}, {0, NULL}}};
static Service *storage_new(uint64_t size) {
    Blob *b = calloc(1, sizeof *b); b->size = size; b->data = calloc(1, size ? size : 1);
    Service *st = service_new(am_storage.name, &am_storage); st->state = b; return st;
}

extern const uint8_t g_user_id[16];
/* ---- library applets (keyboard, user select, error, web...): there is no system applet here, so an applet
 * finishes as soon as it is started, as if the player had closed it. Output data where the caller expects some:
 * keyboard = cancelled, user select = the local user, others = none. */
typedef struct { uint32_t id, mode; Service *out; uint32_t state_ev, out_ev, inter_ev; } Applet;
static uint32_t la_state_event(Service *s, IpcReq *r) { out_copy(r, ((Applet *)s->state)->state_ev); return 0; }
static uint32_t la_completed(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 1); return 0; }
static uint32_t la_start(Service *s, IpcReq *r) {
    Applet *a = s->state;
    if (a->id == 0x11) {                      /* software keyboard: result 1 = cancelled, empty text */
        a->out = storage_new(0x7D8); *(uint32_t *)((Blob *)a->out->state)->data = 1;
    } else if (a->id == 0x10) {               /* player select: result 0, the local user */
        a->out = storage_new(0x18); memcpy(((Blob *)a->out->state)->data + 8, g_user_id, 16);
    } else if (a->id == 0x13 || a->id == 0x17 || a->id == 0x19) {   /* web / offline web / wifi auth: closed by the user */
        a->out = storage_new(0x1010);                                 /* WebCommonReturnValue {exit reason, url[0x1000], url size} */
        *(uint32_t *)((Blob *)a->out->state)->data = 1;               /* exit reason: closed with the back button */
    }
    klog("am: library applet %#x started (mode %u) -> closed at once%s", a->id, a->mode, a->out ? " with output" : "");
    return 0;
}
static uint32_t la_pop_out(Service *s, IpcReq *r) {
    Applet *a = s->state;
    if (!a->out) return 0x680;                /* no data */
    out_obj(r, a->out); a->out = NULL; return 0;
}
static uint32_t la_pop_inter(Service *s, IpcReq *r) { return 0x680; }
/* PushInData: the error applet (0xE) gets the error to show; log it (no error screen exists here) */
static uint32_t la_push_in(Service *s, IpcReq *r) {
    Applet *a = s->state;
    if (a->id == 0xE && r->nobjs_in && r->objs_in[0] && r->objs_in[0]->state) {
        Blob *b = r->objs_in[0]->state; char hex[3 * 48 + 1] = {0};
        for (uint64_t i = 0; i < b->size && i < 48; i++) snprintf(hex + 3 * i, 4, "%02x ", b->data[i]);
        klog("am: error applet input (%llu bytes): %s", (unsigned long long)b->size, hex);
    }
    return 0;
}
static uint32_t la_out_event(Service *s, IpcReq *r) { out_copy(r, ((Applet *)s->state)->out_ev); return 0; }
static uint32_t la_inter_event(Service *s, IpcReq *r) { out_copy(r, ((Applet *)s->state)->inter_ev); return 0; }
DEF(am_applet_accessor, "am:ILibraryAppletAccessor", {0, la_state_event}, {1, la_completed}, {10, la_start},
    {20, ok}, {25, ok}, {30, ok}, {50, ok}, {60, ok}, {100, la_push_in}, {101, la_pop_out}, {102, ok}, {103, ok},
    {104, la_pop_inter}, {105, la_out_event}, {106, la_inter_event}, {150, ok});
static uint32_t lc_create_applet(Service *s, IpcReq *r) {
    Applet *a = calloc(1, sizeof *a); a->id = RIN(uint32_t, 0); a->mode = RIN(uint32_t, 4);
    a->state_ev = event_create("applet state changed", 1);
    a->out_ev = event_create("applet out data", 1);
    a->inter_ev = event_create("applet interactive out data", 0);
    Service *acc = service_new(am_applet_accessor.name, &am_applet_accessor); acc->state = a; out_obj(r, acc);
    klog("am: CreateLibraryApplet(%#x, mode %u)", a->id, a->mode);
    return 0;
}
static uint32_t lc_create_storage(Service *s, IpcReq *r) {
    uint64_t n = RIN(uint64_t, 0); if (n > 0x1000000) return 0x2A0A;
    out_obj(r, storage_new(n)); return 0;
}
static uint32_t lc_create_tm_storage(Service *s, IpcReq *r) {   /* in: u8 writable, i64 size (+ handle) */
    uint64_t n = RIN(uint64_t, 8); if (n > 0x1000000) return 0x2A0A;
    out_obj(r, storage_new(n)); return 0;
}
DEF(ae_libcreator, "am:ILibraryAppletCreator", {0, lc_create_applet}, {1, ok}, {10, lc_create_storage},
    {11, lc_create_tm_storage}, {12, lc_create_tm_storage});

/* the user this recomp runs as (one local account) */
const uint8_t g_user_id[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x52, 0x45, 0x43, 0x4F, 0x4D, 0x50, 0x00, 0x01};

static uint32_t af_pop_launch_param(Service *s, IpcReq *r) {
    uint32_t kind = RIN(uint32_t, 0);
    if (kind != 2) return 0x2A8;                       /* only "preselected user" exists */
    static int popped; if (popped) return 0x2A8; popped = 1;
    Blob *b = calloc(1, sizeof *b); b->size = 0x88; b->data = calloc(1, 0x88);
    *(uint32_t *)b->data = 0xC79497CA;                 /* magic */
    *(uint32_t *)(b->data + 4) = 1;                    /* an account was selected */
    memcpy(b->data + 8, g_user_id, 16);
    Service *st = service_new(am_storage.name, &am_storage); st->state = b; out_obj(r, st);
    klog("am: PopLaunchParameter(PreselectedUser) -> user handed to the game");
    return 0;
}
static uint32_t af_ensure_save(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 0); return 0; }
uint64_t sys_language_code(void);
static uint32_t af_desired_lang(Service *s, IpcReq *r) { ROUT(uint64_t, 0, sys_language_code()); return 0; } /* SSBU_LANG */
static uint32_t af_notify_running(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 0); return 0; }
static uint32_t af_pseudo_id(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 0x5555AAAA1234ULL); ROUT(uint64_t, 8, 0x1); return 0; }
static uint32_t af_display_version(Service *s, IpcReq *r) {
    memset(r->out, 0, 0x10); memcpy(r->out, "1.0.0", 5); r->out_size = 0x10; return 0; }
static uint32_t af_gpu_err_event(Service *s, IpcReq *r) {
    static uint32_t ev; if (!ev) ev = event_create("gpu error detected", 0); out_copy(r, ev); return 0; }
static uint32_t af_friend_inv_event(Service *s, IpcReq *r) {
    static uint32_t ev; if (!ev) ev = event_create("friend invitation", 0); out_copy(r, ev); return 0; }
static uint32_t af_save_size_max(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 0x4000000); ROUT(uint64_t, 8, 0x4000000); return 0; }
DEF(ae_appfuncs, "am:IApplicationFunctions", {1, af_pop_launch_param}, {20, af_ensure_save}, {21, af_desired_lang},
    {22, ok}, {23, af_display_version}, {25, ok}, {26, af_save_size_max}, {40, af_notify_running}, {50, af_pseudo_id},
    {66, ok}, {67, ok}, {90, ok}, {100, ok}, {101, ok}, {110, ok}, {120, ok}, {130, af_gpu_err_event},
    {140, af_friend_inv_event});

OPENS(ap_common, ae_common) OPENS(ap_self, ae_self) OPENS(ap_window, ae_window) OPENS(ap_audio, ae_audio)
OPENS(ap_display, ae_display) OPENS(ap_libcreator, ae_libcreator) OPENS(ap_appfuncs, ae_appfuncs) OPENS(ap_debug, ae_debug)
DEF(ae_proxy, "am:IApplicationProxy", {0, ap_common}, {1, ap_self}, {2, ap_window}, {3, ap_audio}, {4, ap_display},
    {11, ap_libcreator}, {20, ap_appfuncs}, {1000, ap_debug});
OPENS(ae_open_proxy, ae_proxy)
DEF(appletOE_def, "appletOE", {0, ae_open_proxy});

/* ---------------------------------------------------------------- pctl (parental controls: none set) */
static uint32_t pc_false(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 0); return 0; }
static uint32_t pc_zero32(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
DEF(pctl_svc, "pctl:IParentalControlService", {1, ok}, {1001, ok}, {1002, ok}, {1003, ok}, {1004, ok}, {1005, ok},
    {1006, pc_false}, {1007, ok}, {1013, ok}, {1031, pc_false}, {1032, pc_zero32}, {1033, ok}, {1034, ok},
    {1035, pc_false}, {1036, pc_false}, {1037, pc_false}, {1038, ok}, {1039, pc_zero32}, {1040, pc_zero32},
    {1041, ok}, {1042, ok}, {1043, ok}, {1044, ok}, {1045, ok}, {1061, ok}, {1062, ok}, {1063, ok}, {1064, ok},
    {1065, pc_false}, {1403, pc_false}, {1404, ok}, {1405, ok}, {1406, ok}, {1411, ok}, {1421, ok}, {1422, ok},
    {1423, ok}, {1424, ok}, {1425, ok}, {1426, ok}, {1427, ok}, {1432, ok}, {1451, ok}, {1452, ok}, {1453, pc_false},
    {1454, ok}, {1455, pc_false}, {1456, ok}, {1471, ok}, {1472, ok}, {1473, ok}, {1474, ok}, {1475, ok});
OPENS(pctl_create, pctl_svc)
DEF(pctl_def, "pctl", {0, pctl_create}, {1, pctl_create});
DEF(pctl_s_def, "pctl:s", {0, pctl_create}, {1, pctl_create});
DEF(pctl_a_def, "pctl:a", {0, pctl_create}, {1, pctl_create});
DEF(pctl_r_def, "pctl:r", {0, pctl_create}, {1, pctl_create});

/* ---------------------------------------------------------------- time (host clock, UTC) */
#include <time.h>
static const uint8_t k_clock_src[16] = {0x52,0x45,0x43,0x4F,0x4D,0x50,0x2D,0x53,0x54,0x45,0x41,0x44,0x59,0x00,0x00,0x01};
static uint64_t steady_seconds(void) { return ticks_now() / 19200000ULL + 1000; }
static uint32_t clk_get_time(Service *s, IpcReq *r) { ROUT(uint64_t, 0, (uint64_t)time(NULL)); return 0; }
static uint32_t clk_get_ctx(Service *s, IpcReq *r) {
    /* SystemClockContext: offset (posix - steady) + SteadyClockTimePoint {value, source id} */
    uint64_t st = steady_seconds();
    ROUT(uint64_t, 0, (uint64_t)time(NULL) - st); ROUT(uint64_t, 8, st);
    memcpy(r->out + 16, k_clock_src, 16); r->out_size = 32; return 0;
}
DEF(time_sysclock, "time:ISystemClock", {0, clk_get_time}, {1, ok}, {2, clk_get_ctx}, {3, ok});
static uint32_t steady_point(Service *s, IpcReq *r) {
    ROUT(uint64_t, 0, steady_seconds()); memcpy(r->out + 8, k_clock_src, 16); r->out_size = 24; return 0; }
static uint32_t steady_zero64(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 0); return 0; }
static uint32_t steady_rtc(Service *s, IpcReq *r) { ROUT(uint64_t, 0, (uint64_t)time(NULL)); return 0; }
DEF(time_steady, "time:ISteadyClock", {0, steady_point}, {2, steady_zero64}, {3, ok}, {100, steady_rtc},
    {101, ok}, {200, steady_zero64}, {201, ok});
static void calendar_out(IpcReq *r, uint64_t posix) {
    time_t t = (time_t)posix; struct tm g; gmtime_s(&g, &t);
    ROUT(uint16_t, 0, (uint16_t)(g.tm_year + 1900)); ROUT(uint8_t, 2, (uint8_t)(g.tm_mon + 1)); ROUT(uint8_t, 3, (uint8_t)g.tm_mday);
    ROUT(uint8_t, 4, (uint8_t)g.tm_hour); ROUT(uint8_t, 5, (uint8_t)g.tm_min); ROUT(uint8_t, 6, (uint8_t)g.tm_sec); ROUT(uint8_t, 7, 0);
    /* CalendarAdditionalInfo */
    ROUT(uint32_t, 8, (uint32_t)g.tm_wday); ROUT(uint32_t, 12, (uint32_t)g.tm_yday);
    memset(r->out + 16, 0, 8); memcpy(r->out + 16, "UTC", 3);
    ROUT(uint32_t, 24, 0); ROUT(int32_t, 28, 0);
}
static uint32_t tz_location(Service *s, IpcReq *r) { memset(r->out, 0, 0x24); memcpy(r->out, "UTC", 3); r->out_size = 0x24; return 0; }
static uint32_t tz_count(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 1); return 0; }
static uint32_t tz_version(Service *s, IpcReq *r) { memset(r->out, 0, 0x10); memcpy(r->out, "2018e", 5); r->out_size = 0x10; return 0; }
static uint32_t tz_load_rule(Service *s, IpcReq *r) {
    for (int i = 0; i < r->nb; i++) memset(g_mem + r->b[i].addr, 0, r->b[i].size);
    return 0; }
static uint32_t tz_to_cal(Service *s, IpcReq *r) { calendar_out(r, RIN(uint64_t, 0)); return 0; }
static uint32_t tz_to_posix(Service *s, IpcReq *r) {
    struct tm g = {0};
    g.tm_year = RIN(uint16_t, 0) - 1900; g.tm_mon = RIN(uint8_t, 2) - 1; g.tm_mday = RIN(uint8_t, 3);
    g.tm_hour = RIN(uint8_t, 4); g.tm_min = RIN(uint8_t, 5); g.tm_sec = RIN(uint8_t, 6);
    int64_t t = (int64_t)_mkgmtime(&g);
    if (r->nc) { WR64(r->c[0].addr, (uint64_t)t); }
    ROUT(uint32_t, 0, 1); return 0;
}
DEF(time_tz, "time:ITimeZoneService", {0, tz_location}, {1, ok}, {2, tz_count}, {3, tz_count}, {4, tz_load_rule},
    {5, tz_version}, {100, tz_to_cal}, {101, tz_to_cal}, {201, tz_to_posix}, {202, tz_to_posix});
OPENS(time_open_sys, time_sysclock) OPENS(time_open_steady, time_steady) OPENS(time_open_tz, time_tz)
static uint32_t time_ctx_ok(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 1); return 0; }
/* GetSharedMemoryNativeHandle (cmd 20, used by newer SDKs such as the 13.0.5 build): 0x1000 bytes that nn::time
 * reads instead of IPC. Each field is a lock-free pair {u32 counter; T value[2]} (reader takes value[counter & 1]):
 *   0x00 steady clock context {u64 internal offset (ns), clock source id}  (time = offset + ticks in ns)
 *   0x38 local system clock context {s64 offset, steady time point {s64 seconds, source id}}
 *   0x80 network system clock context (same), 0xC8 automatic correction enabled (bool).
 * Values match the IPC answers above (steady_seconds = ticks / 19.2 MHz + 1000, offset = posix - steady). */
static uint32_t g_time_shmem;
static uint32_t time_get_shmem(Service *s, IpcReq *r) {
    if (!g_time_shmem) {
        g_time_shmem = shmem_create("time", 0x1000);
        KObject *o = handle_get(g_time_shmem); uint8_t *m = o->shmem->host;
        uint64_t st = steady_seconds(), off = (uint64_t)time(NULL) - st;
        for (int k = 0; k < 2; k++) {
            uint8_t *sc = m + 0x08 + 0x18 * k;
            *(uint64_t *)sc = 1000ULL * 1000000000ULL; memcpy(sc + 8, k_clock_src, 16);
            for (int c = 0; c < 2; c++) {
                uint8_t *x = m + (c ? 0x88 : 0x40) + 0x20 * k;
                *(uint64_t *)x = off; *(uint64_t *)(x + 8) = st; memcpy(x + 16, k_clock_src, 16);
            }
        }
        klog("time: shared memory created (steady %llu s, system offset %llu)", (unsigned long long)st, (unsigned long long)off);
    }
    out_copy(r, g_time_shmem); return 0;
}
DEF(time_u_def, "time:u", {0, time_open_sys}, {1, time_open_sys}, {2, time_open_steady}, {3, time_open_tz},
    {4, time_open_sys}, {5, time_open_sys}, {20, time_get_shmem}, {100, time_ctx_ok}, {101, time_ctx_ok}, {200, time_ctx_ok});
static ServiceDef time_a_def, time_s_def;

/* ---------------------------------------------------------------- acc (one local account "Player") */
extern const uint8_t g_user_id[16];
static int uid_is_ours(const uint8_t *u) { return !memcmp(u, g_user_id, 16); }
static uint32_t acc_count(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 1); return 0; }
static uint32_t acc_exists(Service *s, IpcReq *r) { ROUT(uint8_t, 0, uid_is_ours(r->in) ? 1 : 0); return 0; }
static uint32_t acc_list(Service *s, IpcReq *r) {
    IpcBuf *o = r->nc ? &r->c[0] : (r->nb ? &r->b[0] : NULL);
    if (o && o->size) { memset(g_mem + o->addr, 0, o->size); if (o->size >= 16) memcpy(g_mem + o->addr, g_user_id, 16); }
    return 0;
}
static uint32_t acc_uid_out(Service *s, IpcReq *r) { memcpy(r->out, g_user_id, 16); r->out_size = 16; return 0; }
static uint32_t acc_false(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 0); return 0; }
static void profile_base(uint8_t *p) {          /* ProfileBase: uid, last edit timestamp, nickname[0x20] */
    memset(p, 0, 0x38); memcpy(p, g_user_id, 16); *(uint64_t *)(p + 16) = 1546300800ULL;
    const char *nick = getenv("SSBU_NICK");     /* online play: the name the other players see (UTF-8, cut on a char) */
    size_t n = nick && *nick ? strlen(nick) : 0;
    if (n > 31) { n = 31; while (n && (nick[n] & 0xC0) == 0x80) n--; }
    if (n) memcpy(p + 24, nick, n); else memcpy(p + 24, "Player", 6);
}
static uint32_t prof_get(Service *s, IpcReq *r) {
    profile_base(r->out); r->out_size = 0x38;
    IpcBuf *o = r->nc ? &r->c[0] : (r->nb ? &r->b[0] : NULL);
    if (o) memset(g_mem + o->addr, 0, o->size);    /* UserData: defaults */
    return 0;
}
static uint32_t prof_get_base(Service *s, IpcReq *r) { profile_base(r->out); r->out_size = 0x38; return 0; }
static uint32_t prof_image_size(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
static uint32_t prof_load_image(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
DEF(acc_profile, "acc:IProfile", {0, prof_get}, {1, prof_get_base}, {10, prof_image_size}, {11, prof_load_image});
OPENS(acc_get_profile, acc_profile)
static uint32_t mgr_account_id(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 0x0123456789ABCDEFULL); return 0; }
DEF(acc_manager, "acc:IManagerForApplication", {0, ok}, {1, mgr_account_id});
OPENS(acc_get_manager, acc_manager)
DEF(acc_u0_def, "acc:u0", {0, acc_count}, {1, acc_exists}, {2, acc_list}, {3, acc_list}, {4, acc_uid_out},
    {5, acc_get_profile}, {50, acc_false}, {51, acc_uid_out}, {100, ok}, {101, acc_get_manager}, {102, ok},
    {110, ok}, {111, ok}, {130, acc_false}, {131, ok}, {140, acc_list}, {141, acc_list});

/* ---------------------------------------------------------------- hid (controllers; shared memory = input state) */
uint64_t g_hid_shmem_guest;       /* where the game mapped it (0 until mapped) */
static uint32_t g_hid_shmem_handle;
uint32_t shmem_create(const char *name, uint64_t size);
static uint32_t hid_get_shmem(Service *s, IpcReq *r) {
    if (!g_hid_shmem_handle) g_hid_shmem_handle = shmem_create("hid", 0x40000);
    out_copy(r, g_hid_shmem_handle); return 0;
}
DEF(hid_applet_res, "hid:IAppletResource", {0, hid_get_shmem});
OPENS(hid_create_applet_res, hid_applet_res)
static uint32_t hid_event(Service *s, IpcReq *r) { out_copy(r, event_create("hid event", 0)); return 0; }
/* AcquireNpadStyleSetUpdateEventHandle (npad id, aruid, cookie): one event per npad, created signalled because
 * player 1's Pro Controller is already connected when the game asks */
int hid_npad_index(uint32_t id);
uint32_t hid_npad_style(uint32_t id);
static uint32_t g_npad_style_ev[10];
/* hid.c, when a player's controller appears: tells the game that npad's style set changed */
void hid_npad_style_changed(int i) { if (i >= 0 && i < 10 && g_npad_style_ev[i]) event_signal(g_npad_style_ev[i]); }
static uint32_t hid_style_event(Service *s, IpcReq *r) {
    uint32_t *ev = g_npad_style_ev, id = RIN(uint32_t, 0);
    int i = hid_npad_index(id);
    if (i < 0) { out_copy(r, event_create("npad style (unknown id)", 0)); return 0; }
    if (!ev[i]) ev[i] = event_create("npad style set update", hid_npad_style(id) != 0);
    out_copy(r, ev[i]);
    return 0;
}
static uint32_t hid_u32_zero(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
/* vibration: CreateActiveVibrationDeviceList opens an object whose ActivateVibrationDevice (0) just succeeds;
 * GetVibrationDeviceInfo (handle) -> {type 1 = linear resonant actuator, position 1 left / 2 right} */
DEF(hid_vib_list, "hid:IActiveVibrationDeviceList", {0, ok});
OPENS(hid_create_vib_list, hid_vib_list)
static uint32_t hid_vib_info(Service *s, IpcReq *r) {
    uint32_t handle = RIN(uint32_t, 0);
    ROUT(uint32_t, 0, 1); ROUT(uint32_t, 4, ((handle >> 16) & 0xFF) == 1 ? 2 : 1);
    return 0;
}
static uint32_t hid_style_set(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0x1F); return 0; }  /* fullkey|handheld|joydual|left|right */
static uint32_t hid_joy_hold(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 0); return 0; }
DEF(hid_def, "hid", {0, hid_create_applet_res}, {1, ok}, {11, ok}, {21, ok}, {31, ok}, {40, hid_event}, {66, ok},
    {79, ok}, {82, ok}, {100, ok}, {101, hid_style_set}, {102, ok}, {103, ok}, {104, ok}, {106, hid_style_event},
    {107, ok}, {108, hid_u32_zero}, {109, ok}, {120, ok}, {121, hid_joy_hold}, {122, ok}, {123, ok}, {124, ok},
    {125, ok}, {128, ok}, {129, hid_u32_zero}, {130, ok}, {200, hid_vib_info}, {201, ok}, {203, hid_create_vib_list}, {206, ok},
    {208, ok}, {209, ok}, {210, ok}, {211, ok}, {212, ok}, {300, ok}, {301, ok}, {302, ok}, {303, ok}, {1000, ok});

/* ---------------------------------------------------------------- friend (offline: no friends, nothing to sync) */
static uint32_t fr_event(Service *s, IpcReq *r) { out_copy(r, event_create("friends", 0)); return 0; }
static uint32_t fr_zero32(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
static uint32_t fr_none(Service *s, IpcReq *r) { return 0x3C82; }   /* friends: no notification / not found */
DEF(fr_service, "friend:IFriendService", {0, fr_event}, {1, ok}, {10100, fr_zero32}, {10101, fr_zero32},
    {10102, ok}, {10110, fr_zero32}, {10120, fr_zero32}, {10121, fr_zero32}, {10200, ok}, {10211, ok},
    {10400, fr_zero32}, {10420, fr_zero32}, {10421, fr_zero32}, {10500, ok}, {10600, ok}, {10601, ok},
    {10610, ok}, {10700, ok}, {10701, ok}, {10702, ok}, {11000, ok}, {20100, fr_zero32}, {20101, fr_zero32},
    {20102, ok}, {20103, ok}, {20104, ok}, {20110, ok}, {20401, ok}, {20500, ok}, {20501, ok}, {20600, ok},
    {20700, ok}, {20701, ok}, {20800, ok}, {20801, ok}, {20900, ok}, {21000, ok}, {22000, ok});
static uint32_t fr_notif_event(Service *s, IpcReq *r) { out_copy(r, event_create("friend notification", 0)); return 0; }
DEF(fr_notification, "friend:INotificationService", {0, fr_notif_event}, {1, ok}, {2, fr_none});
OPENS(fr_create_service, fr_service) OPENS(fr_create_notif, fr_notification)
DEF(friend_u_def, "friend:u", {0, fr_create_service}, {1, fr_create_notif}, {2, ok});

/* ---------------------------------------------------------------- bcat (offline: empty delivery cache) */
static uint32_t bc_zero32(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
static uint32_t bc_not_found(Service *s, IpcReq *r) { return 0x27A; }            /* bcat: not found */
static uint32_t bc_progress_event(Service *s, IpcReq *r) { out_copy(r, event_create("bcat progress", 1)); return 0; }
static uint32_t bc_progress_impl(Service *s, IpcReq *r) {
    IpcBuf *o = r->nb ? &r->b[0] : (r->nc ? &r->c[0] : NULL);
    if (o) { memset(g_mem + o->addr, 0, o->size); if (o->size >= 4) WR32(o->addr, 9); }    /* status: done */
    return 0;
}
DEF(bc_progress, "bcat:IDeliveryCacheProgressService", {0, bc_progress_event}, {1, bc_progress_impl});
OPENS(bc_request_sync, bc_progress)
DEF(bc_service, "bcat:IBcatService", {10100, bc_request_sync}, {10101, bc_request_sync}, {10102, bc_request_sync},
    {10200, ok}, {10201, ok}, {10202, ok}, {30100, ok}, {30101, ok}, {30200, ok}, {30201, ok}, {30202, ok},
    {30203, ok}, {30204, ok}, {30205, ok}, {30210, ok}, {30211, ok}, {30212, ok}, {30213, ok}, {30300, ok}, {90100, ok});
DEF(bc_file, "bcat:IDeliveryCacheFileService", {0, bc_not_found}, {1, bc_zero32}, {2, bc_zero32}, {3, ok});
DEF(bc_dir, "bcat:IDeliveryCacheDirectoryService", {0, bc_not_found}, {1, bc_zero32}, {2, bc_zero32});
OPENS(bc_create_file, bc_file) OPENS(bc_create_dir, bc_dir)
DEF(bc_storage, "bcat:IDeliveryCacheStorageService", {0, bc_create_file}, {1, bc_create_dir}, {10, bc_zero32});
OPENS(bc_create_service, bc_service) OPENS(bc_create_storage, bc_storage)
DEF(bcat_u_def, "bcat:u", {0, bc_create_service}, {1, bc_create_storage}, {2, bc_create_service}, {3, bc_create_storage});

/* ---------------------------------------------------------------- mii (empty Mii database) */
static uint32_t mii_zero8(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 0); return 0; }
static uint32_t mii_zero32(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
/* CharInfo (0x58 bytes) that passes nn::mii validation: non-null create id, non-empty nickname, every field in range
   (an all-zero CharInfo is invalid: null id, empty name, eye_y/eyebrow_y below their minimum of 3). */
static void mii_fill_charinfo(uint8_t *o, unsigned seed) {
    static const uint8_t body[0x58 - 0x26] = {
        0, 0, 0, 64, 64, 0, 0,          /* font_region favorite_color gender height build type region_move */
        0, 0, 0, 0,                     /* faceline type color wrinkle make */
        33, 1, 0,                       /* hair type color flip */
        2, 8, 4, 3, 4, 2, 12,           /* eye type color scale aspect rotate x y */
        6, 1, 4, 3, 6, 2, 10,           /* eyebrow type color scale aspect rotate x y */
        1, 4, 9,                        /* nose type scale y */
        23, 19, 4, 3, 13,               /* mouth type color scale aspect y */
        8, 0, 0, 4, 10,                 /* beard color type, mustache type scale y */
        0, 8, 4, 10,                    /* glasses type color scale y */
        0, 4, 2, 20, 0 };               /* mole type scale x y, reserved */
    static const char name[] = "Mii";
    unsigned x = seed * 2654435761u + 0x9E3779B9u;
    memset(o, 0, 0x58);
    for (int i = 0; i < 16; i++) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; o[i] = (uint8_t)x; }
    o[6] = (o[6] & 0x0F) | 0x40; o[8] = (o[8] & 0x3F) | 0x80;          /* UUID v4 / RFC 4122 variant */
    for (int i = 0; name[i]; i++) o[0x10 + 2 * i] = (uint8_t)name[i];  /* UTF-16LE nickname */
    memcpy(o + 0x26, body, sizeof body);
    if (seed) {  /* BuildRandom: vary looks a little, all within range */
        o[0x27] = x % 12; o[0x28] = (x >> 4) & 1; o[0x2E] = (x >> 5) % 10; o[0x31] = (x >> 9) % 132;
        o[0x32] = (x >> 17) % 8; o[0x34] = (x >> 20) % 60; o[0x45] = (x >> 26) % 36;
    }
}
static unsigned mii_seed = 1;
static uint32_t mii_charinfo(Service *s, IpcReq *r) { mii_fill_charinfo(r->out, 0); r->out_size = 0x58; return 0; }
static uint32_t mii_random(Service *s, IpcReq *r) { mii_fill_charinfo(r->out, mii_seed++); r->out_size = 0x58; return 0; }
DEF(mii_db, "mii:IDatabaseService", {0, mii_zero8}, {1, mii_zero8}, {2, mii_zero32}, {3, mii_zero32}, {4, mii_zero32},
    {5, mii_charinfo}, {6, mii_random}, {7, mii_charinfo}, {8, mii_zero32}, {9, mii_zero32}, {10, mii_zero32},
    {11, ok}, {12, ok}, {13, ok}, {14, ok}, {15, ok}, {16, ok}, {17, ok}, {18, ok}, {19, ok}, {20, mii_zero8},
    {21, ok}, {22, ok});
OPENS(mii_get_db, mii_db)
DEF(mii_e_def, "mii:e", {0, mii_get_db});
static ServiceDef mii_u_def;

/* ---------------------------------------------------------------- nifm (offline: every request fails "no network") */
#define NIFM_NO_NETWORK 0xD46E   /* nifm (module 110): connection not available */
typedef struct { uint32_t ev_state, ev_done; int submitted; } NifmReq;
static uint32_t nr_state(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 1); return 0; }   /* free: not accepted */
static uint32_t nr_result(Service *s, IpcReq *r) { return ((NifmReq *)s->state)->submitted ? NIFM_NO_NETWORK : 0; }
static uint32_t nr_events(Service *s, IpcReq *r) {
    NifmReq *q = s->state; out_copy(r, q->ev_state); out_copy(r, q->ev_done); return 0; }
static uint32_t nr_submit(Service *s, IpcReq *r) {
    NifmReq *q = s->state; q->submitted = 1; event_signal(q->ev_state); event_signal(q->ev_done); return 0; }
static uint32_t nr_zero32(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
DEF(nifm_request, "nifm:IRequest", {0, nr_state}, {1, nr_result}, {2, nr_events}, {3, ok}, {4, nr_submit}, {5, ok},
    {6, ok}, {8, ok}, {9, ok}, {10, ok}, {11, ok}, {12, ok}, {13, ok}, {14, ok}, {15, ok}, {16, ok}, {17, ok},
    {18, ok}, {19, ok}, {20, nr_zero32}, {21, ok}, {22, ok}, {23, ok}, {24, ok}, {25, ok});
static uint32_t ng_create_request(Service *s, IpcReq *r) {
    NifmReq *q = calloc(1, sizeof *q);
    q->ev_state = event_create("nifm request state", 0); q->ev_done = event_create("nifm request done", 0);
    Service *o = service_new(nifm_request.name, &nifm_request); o->state = q; out_obj(r, o); return 0;
}
static uint32_t ng_client_id(Service *s, IpcReq *r) {
    IpcBuf *o = r->nc ? &r->c[0] : (r->nb ? &r->b[0] : NULL);
    if (o && o->size >= 4) WR32(o->addr, 1);
    return 0;
}
static uint32_t ng_no_net(Service *s, IpcReq *r) { return NIFM_NO_NETWORK; }
static uint32_t ng_false(Service *s, IpcReq *r) { ROUT(uint8_t, 0, 0); return 0; }
DEF(nifm_scan, "nifm:IScanRequest", {0, ok}, {1, ng_false}, {2, ok}, {3, ok});
OPENS(ng_create_scan, nifm_scan)
DEF(nifm_general, "nifm:IGeneralService", {1, ng_client_id}, {2, ng_create_scan}, {4, ng_create_request},
    {5, ng_no_net}, {12, ng_no_net}, {18, ng_no_net}, {21, ng_false}, {22, ng_false});
OPENS(nifm_create_general, nifm_general)
DEF(nifm_u_def, "nifm:u", {4, nifm_create_general}, {5, nifm_create_general});

void fs_register(void);
void nvdrv_register(void);
void vi_register(void);
void audio_register(void);
void ro_register(void);
void pl_register(void);
void services_register_all(void) {
    ro_register();
    pl_register();
    { void services2_register(void); services2_register(); }
    { void net_register(void); net_register(); }
    service_register(&nifm_u_def);
    mii_u_def = mii_e_def; mii_u_def.name = "mii:u"; service_register(&mii_e_def); service_register(&mii_u_def);
    audio_register();
    service_register(&bcat_u_def);
    service_register(&friend_u_def);
    vi_register();
    service_register(&hid_def);
    service_register(&acc_u0_def);
    nvdrv_register();
    time_a_def = time_u_def; time_a_def.name = "time:a"; time_s_def = time_u_def; time_s_def.name = "time:s";
    service_register(&time_u_def); service_register(&time_a_def); service_register(&time_s_def);
    fs_register();
    service_register(&pctl_def); service_register(&pctl_s_def); service_register(&pctl_a_def); service_register(&pctl_r_def);
    service_register(&lm_def);
    service_register(&apm_def);
    service_register(&appletOE_def);
}
