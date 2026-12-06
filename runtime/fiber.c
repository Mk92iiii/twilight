/* fiber.c - nn::os fibers on top of native Windows fibers.
 *
 * The sdk keeps all fiber bookkeeping in ordinary code and isolates the machine-level switch in two functions:
 *   FiberImplByHorizon::Initialize(fiber, entry)  builds a 0xF0-byte register frame at the top of the fiber stack
 *                                                (x0 = fiber, x30 = entry) and stores its address in fiber+0x50;
 *   DispatchFiberContext(save_slot, load_slot)    saves callee-saved registers, stores sp in *save_slot, loads sp
 *                                                from *load_slot, restores registers and "returns" into the target.
 * A recompiled program cannot switch stacks under a C call chain, so both are replaced: every guest context gets its
 * own host fiber and its own register file (Ctx); a switch is a Windows SwitchToFiber.
 * Contexts are identified by the VALUE stored in a slot, like the real code (which stores a stack pointer there): the
 * sdk copies those values between slots (e.g. into stack variables), so slot addresses are not stable. A fiber's key
 * is the frame address Initialize stores in fiber+0x50; a thread context leaving for the first time gets a unique
 * token, written into the save slot exactly where the real code writes its stack pointer. */
#include <stdlib.h>
#include "kernel.h"

typedef struct HostFiber {
    uint64_t slot;          /* key: the context value stored in slots (frame address, or a token for threads) */
    void *hf;               /* host fiber (NULL until first entered) */
    Ctx ctx;                /* this context's guest registers */
    Ctx *live;              /* register file used while running (ctx, or the thread's own Ctx for thread contexts) */
    uint64_t entry, arg, stack_top;
} HostFiber;

#define FMAP 65536
static HostFiber *g_map[FMAP];
static SRWLOCK g_flock = SRWLOCK_INIT;
static __thread HostFiber *t_cur;   /* context currently running on this host thread */
static __thread void *t_thread_fiber;

static HostFiber **find_slot(uint64_t slot) {
    uint64_t h = (slot >> 4) * 0x9E3779B97F4A7C15ULL;
    for (unsigned i = 0; i < FMAP; i++) {
        HostFiber **p = &g_map[(h + i) % FMAP];
        if (!*p || (*p)->slot == slot) return p;
    }
    kpanic("fiber map full");
}
static HostFiber *lookup(uint64_t slot) {
    AcquireSRWLockShared(&g_flock); HostFiber *f = *find_slot(slot); ReleaseSRWLockShared(&g_flock); return f;
}
static HostFiber *get_or_add(uint64_t slot) {
    AcquireSRWLockExclusive(&g_flock);
    HostFiber **p = find_slot(slot);
    if (!*p) { *p = calloc(1, sizeof **p); (*p)->slot = slot; (*p)->live = &(*p)->ctx; }
    HostFiber *f = *p;
    ReleaseSRWLockExclusive(&g_flock);
    return f;
}

static void (*g_orig_init)(Ctx *);

/* FiberImplByHorizon::Initialize(FiberType *fiber, void (*entry)(FiberType *)) */
static void hook_fiber_init(Ctx *c) {
    uint64_t fiber = c->x[0], entry = c->x[1];
    g_orig_init(c);                          /* keep the guest-visible state exactly as the sdk builds it */
    uint64_t frame = RD64(fiber + 0x50);
    HostFiber *f = get_or_add(frame);
    f->entry = entry; f->arg = fiber; f->stack_top = frame + 0xF0;
    /* (re)initialised fiber starts fresh; the guest is not running it, so its old host fiber can go */
    if (f->hf && f != t_cur) DeleteFiber(f->hf);
    f->hf = NULL;
}

static void WINAPI fiber_main(void *p) {
    HostFiber *f = p;
    t_cur = f;
    Ctx *c = f->live;
    c->x[0] = f->arg; c->x[29] = 0; c->x[30] = 0; c->x[31] = f->stack_top;
    rt_call(c, f->entry);
    kpanic("guest fiber entry %#llx returned", (unsigned long long)f->entry);
}

/* DispatchFiberContext(FiberContext **save, FiberContext **load) */
static void hook_dispatch(Ctx *c) {
    uint64_t save = c->x[0], load = c->x[1];
    if (!t_thread_fiber) t_thread_fiber = ConvertThreadToFiber(NULL);
    HostFiber *me = t_cur;
    if (!me) {                               /* first switch away from the thread's own context */
        static volatile LONG64 next_token;
        uint64_t token = 0x7FF0000000000000ULL | (uint64_t)(InterlockedIncrement64(&next_token) << 4);
        me = get_or_add(token);
        me->hf = t_thread_fiber; me->live = c; t_cur = me;
    }
    WR64(save, me->slot);                    /* where the real code stores the stack pointer it leaves */
    uint64_t key = RD64(load);
    HostFiber *to = lookup(key);
    if (!to) kpanic("fiber: switch to unknown context %#llx (slot %#llx, lr %#llx)", (unsigned long long)key,
                    (unsigned long long)load, (unsigned long long)c->x[30]);
    /* the target may be resumed by another thread than the one that left it: give it this thread's TLS */
    to->live->tpidrro = c->tpidrro; to->live->tpidr = c->tpidr; to->live->user = c->user;
    if (!to->hf) {
        to->hf = CreateFiberEx(64 << 10, 32u << 20, FIBER_FLAG_FLOAT_SWITCH, fiber_main, to);
        if (!to->hf) kpanic("CreateFiberEx failed (%lu)", GetLastError());
        to->ctx = *c;                        /* start from a sane register file (fpcr etc.) */
        to->live = &to->ctx;
    }
    if (to == me) { c->x[0] = 0; return; }
    SwitchToFiber(to->hf);
    /* resumed: we are running again on some thread */
    t_cur = me;
    c->x[0] = 0;                             /* Dispatch reloads x0 from the saved frame, which holds 0 */
}

void rt_override(uint64_t addr, void (*fn)(Ctx *), void (**orig)(Ctx *));
#include "gamever.h"
void fiber_init(void) {
    rt_override(GV_FIBER_INIT_A, hook_fiber_init, &g_orig_init);   /* FiberImplByHorizon::Initialize */
    rt_override(GV_FIBER_DISPATCH_A, hook_dispatch, NULL);               /* DispatchFiberContext */
    static void (*orig2)(Ctx *);                                                /* second copy of both in the sdk */
    rt_override(GV_FIBER_INIT_B, hook_fiber_init, &orig2);
    rt_override(GV_FIBER_DISPATCH_B, hook_dispatch, NULL);
}
