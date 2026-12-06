/* rt_stub.c - minimal runtime used only to link-check recompiled modules (step 5 replaces it). */
#include <stdio.h>
#include <stdlib.h>
#include "rt_table.h"

extern const RtFunc rt_table_subsdk0[];
extern const unsigned rt_table_subsdk0_count;
uint8_t *g_mem;

static const RtFunc *lookup(const RtFunc *t, unsigned n, uint64_t a) {
    unsigned lo = 0, hi = n;
    while (lo < hi) { unsigned m = (lo + hi) / 2; if (t[m].addr < a) lo = m + 1; else hi = m; }
    return (lo < n && t[lo].addr == a) ? &t[lo] : NULL;
}
void rt_call(Ctx *c, uint64_t target) {
    const RtFunc *f = lookup(rt_table_subsdk0, rt_table_subsdk0_count, target);
    if (!f) { fprintf(stderr, "rt_call: no function at %#llx\n", (unsigned long long)target); abort(); }
    f->fn(c);
}
void rt_svc(Ctx *c, uint32_t imm) { fprintf(stderr, "svc %#x\n", imm); abort(); }
void rt_trap(Ctx *c, uint64_t pc, uint32_t w) { fprintf(stderr, "trap at %#llx (%08x)\n", (unsigned long long)pc, w); abort(); }
void rt_unimpl(Ctx *c, uint64_t pc, const char *t) { fprintf(stderr, "unimplemented %s at %#llx\n", t, (unsigned long long)pc); abort(); }
uint64_t rt_sysreg_read(Ctx *c, uint32_t s) { fprintf(stderr, "mrs %#x\n", s); return 0; }
void rt_sysreg_write(Ctx *c, uint32_t s, uint64_t v) { fprintf(stderr, "msr %#x\n", s); }
void rt_sys(Ctx *c, uint64_t pc, const char *op, uint64_t a) {}
int main(void) { printf("link ok: %u functions in subsdk0\n", rt_table_subsdk0_count); return 0; }
