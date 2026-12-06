/* ipc.c - HIPC/CMIF message handling, sessions, domains, sm:, and the service registry.
 * Unknown services/commands are logged and answered "success, zero output" so the trace shows the next need. */
#include <stdlib.h>
#include <string.h>
#include "kernel.h"
#include "services.h"

/* ---------------------------------------------------------------- service objects */
static ServiceDef *g_defs[256]; static int g_ndefs;
void service_register(ServiceDef *d) { g_defs[g_ndefs++] = d; }

Service *service_new(const char *name, ServiceDef *def) {
    Service *s = calloc(1, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", name);
    s->def = def;
    if (def && def->init) def->init(s);
    return s;
}
static ServiceDef *find_def(const char *name) {
    for (int i = 0; i < g_ndefs; i++) if (!strcmp(g_defs[i]->name, name)) return g_defs[i];
    return NULL;
}
Service *service_open(const char *name) { return service_new(name, find_def(name)); }

static uint32_t session_new(Service *obj) {
    KSession *s = calloc(1, sizeof *s); s->obj = obj;
    return handle_new(OBJ_SESSION, s);
}

uint32_t ipc_connect_named(const char *name) {
    klog("ConnectToNamedPort(\"%s\")", name);
    if (!strcmp(name, "sm:")) return session_new(service_open("sm:"));
    return 0;
}

/* ---------------------------------------------------------------- message parsing */
static void parse_x(uint32_t w0, uint32_t w1, IpcBuf *b) {
    b->addr = w1 | ((uint64_t)((w0 >> 12) & 0xF) << 32) | ((uint64_t)((w0 >> 6) & 0x7) << 36);
    b->size = w0 >> 16; b->index = w0 & 0x3F;
}
static void parse_abw(uint32_t w0, uint32_t w1, uint32_t w2, IpcBuf *b) {
    b->size = w0 | ((uint64_t)((w2 >> 24) & 0xF) << 32);
    b->addr = w1 | ((uint64_t)((w2 >> 28) & 0xF) << 32) | ((uint64_t)((w2 >> 2) & 0x7) << 36);
    b->index = w2 & 3;  /* flags */
}

uint32_t ipc_request(Ctx *c, uint32_t sh) {
    KObject *o = handle_get(sh);
    if (!o || o->type != OBJ_SESSION) { klog("SendSyncRequest on bad handle %#x", sh); return R_INVALID_HANDLE; }
    KSession *ses = o->session;
    uint8_t *msg = g_mem + c->tpidrro;
    uint32_t *w = (uint32_t *)msg;
    IpcReq rq; memset(&rq, 0, sizeof rq);
    rq.ctx = c;
    uint32_t type = w[0] & 0xFFFF;
    int nx = (w[0] >> 16) & 0xF, na = (w[0] >> 20) & 0xF, nb = (w[0] >> 24) & 0xF, nw = (w[0] >> 28) & 0xF;
    uint32_t data_words = w[1] & 0x3FF, cflag = (w[1] >> 10) & 0xF;
    int k = 2;
    if (w[1] >> 31) {
        uint32_t hd = w[k++];
        int send_pid = hd & 1, ncopy = (hd >> 1) & 0xF, nmove = (hd >> 5) & 0xF;
        if (send_pid) { rq.pid = w[k] | ((uint64_t)w[k + 1] << 32); k += 2; }
        for (int i = 0; i < ncopy; i++) rq.copy_in[rq.ncopy_in++] = w[k++];
        for (int i = 0; i < nmove; i++) rq.move_in[rq.nmove_in++] = w[k++];
    }
    for (int i = 0; i < nx; i++, k += 2) parse_x(w[k], w[k + 1], &rq.x[rq.nx++]);
    for (int i = 0; i < na; i++, k += 3) parse_abw(w[k], w[k + 1], w[k + 2], &rq.a[rq.na++]);
    for (int i = 0; i < nb; i++, k += 3) parse_abw(w[k], w[k + 1], w[k + 2], &rq.b[rq.nb++]);
    k += nw * 3;  /* W (exchange) buffers: unused by the SDK paths we serve */
    uint32_t raw_off = (uint32_t)k * 4;
    uint32_t raw_end = raw_off + data_words * 4;
    if (cflag >= 2) {
        int nc = (int)cflag - 2; uint32_t *cw = (uint32_t *)(msg + raw_end);
        for (int i = 0; i < nc && i < 8; i++) {
            rq.c[rq.nc].addr = cw[2 * i] | ((uint64_t)(cw[2 * i + 1] & 0xFFFF) << 32);
            rq.c[rq.nc].size = cw[2 * i + 1] >> 16; rq.nc++;
        }
    } else if (cflag == 1) {
        /* one C buffer described "inline" at the end: rarely used by the SDK */
    }
    uint32_t aligned = (raw_off + 15) & ~15u;
    uint8_t *raw = msg + aligned;

    if (type == 2) { /* Close */
        if (g_log_ipc) klog("ipc close %s", ses->obj ? ses->obj->name : "?");
        handle_close(sh); return 0;
    }
    Service *target = ses->obj;
    uint32_t dom_cmd = 0, dom_obj = 0, dom_nin = 0;
    uint8_t *cmif = raw;
    if (ses->is_domain && (type == 4 || type == 6)) {
        dom_cmd = raw[0]; dom_nin = raw[1]; dom_obj = *(uint32_t *)(raw + 4);
        cmif = raw + 16;
        if (dom_obj >= 512 || !ses->dom[dom_obj]) { klog("domain: bad object id %u", dom_obj); return R_INVALID_HANDLE; }
        target = ses->dom[dom_obj];
        if (dom_cmd == 2) { if (g_log_ipc) klog("ipc domain close %s#%u", target->name, dom_obj); ses->dom[dom_obj] = NULL; goto reply_empty; }
        uint16_t dlen = *(uint16_t *)(raw + 2);
        uint32_t *ids = (uint32_t *)(cmif + dlen);
        for (uint32_t i = 0; i < dom_nin && i < 8; i++) rq.objs_in[rq.nobjs_in++] = ses->dom[ids[i] < 512 ? ids[i] : 0];
    }
    if (*(uint32_t *)cmif != 0x49434653) { /* 'SFCI' */
        klog("ipc: bad CMIF magic %08x (type %u) on %s, domain=%d raw_off=%u handle %#x", *(uint32_t *)cmif, type, target ? target->name : "?", ses->is_domain, raw_off, sh);
        for (int i = 0; i < 16; i++) klog("   w[%d] = %08x", i, w[i]);
        return R_INVALID_STATE;
    }
    rq.cmd = *(uint32_t *)(cmif + 8);
    rq.in = cmif + 16;
    rq.in_size = raw_end > (uint32_t)(rq.in - msg) ? raw_end - (uint32_t)(rq.in - msg) : 0;
    rq.svc = target;
    uint8_t out[0x200]; memset(out, 0, sizeof out);
    rq.out = out;
    uint32_t result;

    if (type == 5 || type == 7) { /* Control */
        switch (rq.cmd) {
        case 0: /* ConvertCurrentObjectToDomain */
            ses->is_domain = 1; ses->dom[1] = ses->obj; *(uint32_t *)out = 1; rq.out_size = 4; result = 0;
            if (g_log_ipc) klog("ipc %s -> domain (handle %#x)", ses->obj->name, sh);
            break;
        case 2: case 4: /* CloneCurrentObject(Ex): another handle to the same session (shares its domain) */
            rq.move_out[rq.nmove_out++] = handle_new(OBJ_SESSION, ses); result = 0;
            if (g_log_ipc) klog("ipc clone %s (handle %#x)", ses->obj->name, sh);
            break;
        case 3: /* QueryPointerBufferSize */
            *(uint16_t *)out = 0x8000; rq.out_size = 4; result = 0; break;
        default: klog("ipc control cmd %u unknown", rq.cmd); result = 0;
        }
    } else {
        ServiceDef *d = target->def;
        IpcCmdFn fn = NULL;
        if (d) for (int i = 0; d->cmds[i].fn; i++) if (d->cmds[i].id == rq.cmd) { fn = d->cmds[i].fn; break; }
        if (fn) {
            if (g_log_ipc) klog("ipc %s cmd %u", target->name, rq.cmd);
            result = fn(target, &rq);
        } else {
            klog("ipc STUB %s cmd %u (in %u bytes, %d X %d A %d B %d C, %d copy %d move) -> ok, zeros",
                 target->name, rq.cmd, rq.in_size, rq.nx, rq.na, rq.nb, rq.nc, rq.ncopy_in, rq.nmove_in);
            rq.out_size = 0x40; result = 0;
        }
    }

    /* ---------------- reply */
    {
        int dom = ses->is_domain && (type == 4 || type == 6);
        uint32_t nobj = 0, objids[8];
        if (rq.nobjs_out) {
            for (int i = 0; i < rq.nobjs_out; i++) {
                if (dom) {
                    uint32_t id = 1; while (id < 512 && ses->dom[id]) id++;
                    if (id >= 512) kpanic("domain full");
                    ses->dom[id] = rq.objs_out[i]; objids[nobj++] = id;
                } else rq.move_out[rq.nmove_out++] = session_new(rq.objs_out[i]);
            }
        }
        memset(msg, 0, 0x100);
        uint32_t *r = (uint32_t *)msg; int q = 2;
        r[0] = 0;
        if (rq.ncopy_out || rq.nmove_out) {
            r[1] = 1u << 31;
            r[q++] = (rq.ncopy_out << 1) | (rq.nmove_out << 5);
            for (int i = 0; i < rq.ncopy_out; i++) r[q++] = rq.copy_out[i];
            for (int i = 0; i < rq.nmove_out; i++) r[q++] = rq.move_out[i];
        }
        uint32_t off = (uint32_t)q * 4, al = (off + 15) & ~15u;
        uint8_t *p = msg + al;
        if (dom) { *(uint32_t *)p = nobj; p += 16; }
        *(uint32_t *)p = 0x4F434653; /* 'SFCO' */
        *(uint32_t *)(p + 4) = 0; *(uint32_t *)(p + 8) = result; *(uint32_t *)(p + 12) = 0;
        memcpy(p + 16, out, rq.out_size);
        uint8_t *end = p + 16 + ((rq.out_size + 3) & ~3u);
        if (dom) for (uint32_t i = 0; i < nobj; i++) { *(uint32_t *)end = objids[i]; end += 4; }
        uint32_t words = (uint32_t)((end - (msg + off)) + 15) / 4;  /* include alignment padding */
        r[1] |= words;
    }
    return 0;

reply_empty:
    memset(msg, 0, 0x100);
    {
        uint32_t *r = (uint32_t *)msg;
        r[1] = 8;
        uint8_t *p = msg + 16; *(uint32_t *)p = 0; p += 16;
        *(uint32_t *)p = 0x4F434653;
    }
    return 0;
}

/* ---------------------------------------------------------------- sm: */
static uint32_t sm_initialize(Service *s, IpcReq *r) { return 0; }
static uint32_t sm_get_service(Service *s, IpcReq *r) {
    char name[9] = {0}; memcpy(name, r->in, 8);
    uint32_t h = session_new(service_open(name));
    if (g_log_ipc) klog("sm:GetService(\"%s\") -> handle %#x%s", name, h, find_def(name) ? "" : "  [no implementation yet: stub]");
    r->move_out[r->nmove_out++] = h;
    return 0;
}
static ServiceDef sm_def = {"sm:", NULL, {{0, sm_initialize}, {1, sm_get_service}, {0, NULL}}};

void services_register_all(void);
void ipc_init(void) { service_register(&sm_def); services_register_all(); }
