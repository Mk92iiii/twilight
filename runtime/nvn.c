/* nvn.c - NVN interception layer (step 6, approach A).
 * Phase 1 (this file): hook nvnBootstrapLoader; every NVN entry point the game asks for (through the
 * bootstrap loader or nvnDeviceGetProcAddress) is handed back as a "thunk" address. Calling a thunk logs
 * the call and forwards to the original (recompiled) NVN code in the sdk. This gives the exact list and
 * order of NVN functions the game uses; they will then be replaced one by one with a Vulkan backend. */
#include <string.h>
#include <stdlib.h>
#include "kernel.h"

#define THUNK_BASE 0x06000000ULL
#define THUNK_MAX  4096
typedef struct Thunk { char name[96]; uint64_t orig; volatile LONG64 calls; void (*impl)(Ctx *); } Thunk;
static Thunk g_thunk[THUNK_MAX];
static volatile LONG g_nthunk;
static SRWLOCK g_tlock = SRWLOCK_INIT;
static void (*g_orig_bootstrap)(Ctx *);

static void guest_str(uint64_t a, char *out, size_t n) {
    size_t i = 0;
    if (a) for (; i + 1 < n && g_mem[a + i]; i++) out[i] = (char)g_mem[a + i];
    out[i] = 0;
}

int thunk_is(uint64_t a) { return a >= THUNK_BASE && a < THUNK_BASE + 16ULL * THUNK_MAX; }

/* ---------------------------------------------------------------- host implementations (grown step by step) */
static void impl_queue_finish(Ctx *c) { /* TEMPORARY: no GPU yet, pretend the queue drained */ (void)c; }
static const struct { const char *name; void (*fn)(Ctx *); } k_impls[] = {
    {"nvnQueueFinish", impl_queue_finish},
};

static uint64_t thunk_for(const char *name, uint64_t orig) {
    if (!orig) return 0;
    AcquireSRWLockExclusive(&g_tlock);
    for (LONG i = 0; i < g_nthunk; i++)
        if (g_thunk[i].orig == orig && !strcmp(g_thunk[i].name, name)) { ReleaseSRWLockExclusive(&g_tlock); return THUNK_BASE + 16ULL * i; }
    LONG i = g_nthunk;
    if (i >= THUNK_MAX) kpanic("nvn: too many thunks");
    snprintf(g_thunk[i].name, sizeof g_thunk[i].name, "%s", name);
    g_thunk[i].orig = orig;
    for (size_t k = 0; k < sizeof k_impls / sizeof *k_impls; k++)
        if (!strcmp(k_impls[k].name, name)) g_thunk[i].impl = k_impls[k].fn;
    g_nthunk = i + 1;
    ReleaseSRWLockExclusive(&g_tlock);
    return THUNK_BASE + 16ULL * i;
}

static void get_proc_wrapper(Ctx *c, Thunk *t) {
    char name[96]; guest_str(c->x[1], name, sizeof name);
    rt_call(c, t->orig);
    uint64_t real = c->x[0];
    c->x[0] = thunk_for(name, real);
    klog("nvn: GetProcAddress(%s) -> %#llx", name, (unsigned long long)real);
}

void thunk_call(Ctx *c, uint64_t target) {
    Thunk *t = &g_thunk[(target - THUNK_BASE) / 16];
    LONG64 n = InterlockedIncrement64(&t->calls);
    if (n == 1) klog("nvn: first call %s(x0=%#llx x1=%#llx x2=%#llx)", t->name, (unsigned long long)c->x[0],
                     (unsigned long long)c->x[1], (unsigned long long)c->x[2]);
    if (t->impl) { t->impl(c); return; }
    if (!strcmp(t->name, "nvnDeviceGetProcAddress")) { get_proc_wrapper(c, t); return; }
    rt_call(c, t->orig);
    if (n <= 2 && (strstr(t->name, "Initialize") || strstr(t->name, "GetStorageSize")))
        klog("nvn: %s returned %#llx", t->name, (unsigned long long)c->x[0]);
}

/* override for the sdk's nvnBootstrapLoader(const char *name) */
static void hook_bootstrap(Ctx *c) {
    char name[96]; guest_str(c->x[0], name, sizeof name);
    g_orig_bootstrap(c);
    uint64_t real = c->x[0];
    c->x[0] = thunk_for(name, real);
    klog("nvn: nvnBootstrapLoader(%s) -> %#llx", name, (unsigned long long)real);
}

void nvn_dump_stats(void) {
    klog("nvn: %ld entry points handed out; called ones:", (long)g_nthunk);
    for (LONG i = 0; i < g_nthunk; i++)
        if (g_thunk[i].calls) klog("  %8lld  %s", (long long)g_thunk[i].calls, g_thunk[i].name);
}

void rt_override(uint64_t addr, void (*fn)(Ctx *), void (**orig)(Ctx *));
#include "gamever.h"
void nvn_init(void) {
    rt_override(GV_NVN_BOOTSTRAP, hook_bootstrap, &g_orig_bootstrap);  /* sdk!nvnBootstrapLoader */
}
