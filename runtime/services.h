/* services.h - shared types for HLE service implementations. */
#pragma once
#include "kernel.h"

typedef struct IpcBuf { uint64_t addr, size; uint32_t index; } IpcBuf;
typedef struct Service Service;
typedef struct IpcReq {
    Ctx *ctx;
    Service *svc;
    uint32_t cmd;
    uint8_t *in; uint32_t in_size;
    uint8_t *out; uint32_t out_size;
    uint64_t pid;
    uint32_t copy_in[8], ncopy_in, move_in[8], nmove_in;
    uint32_t copy_out[8], ncopy_out, move_out[8], nmove_out;
    Service *objs_in[8]; int nobjs_in;
    Service *objs_out[8]; int nobjs_out;
    IpcBuf x[8], a[8], b[8], c[8]; int nx, na, nb, nc;
} IpcReq;

typedef uint32_t (*IpcCmdFn)(Service *s, IpcReq *r);
typedef struct IpcCmd { uint32_t id; IpcCmdFn fn; } IpcCmd;
typedef struct ServiceDef { const char *name; void (*init)(Service *); IpcCmd cmds[96]; } ServiceDef;
struct Service { char name[48]; ServiceDef *def; void *state; };

void service_register(ServiceDef *d);
Service *service_new(const char *name, ServiceDef *def);
Service *service_open(const char *name);

/* helpers for handlers */
#define RIN(T, off)       (*(T *)(r->in + (off)))
#define ROUT(T, off, v)   do { *(T *)(r->out + (off)) = (v); if (r->out_size < (off) + sizeof(T)) r->out_size = (off) + sizeof(T); } while (0)
static inline void out_obj(IpcReq *r, Service *s) { r->objs_out[r->nobjs_out++] = s; }
static inline void out_copy(IpcReq *r, uint32_t h) { r->copy_out[r->ncopy_out++] = h; }
static inline void out_move(IpcReq *r, uint32_t h) { r->move_out[r->nmove_out++] = h; }
