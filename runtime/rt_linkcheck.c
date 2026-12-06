/* rt_linkcheck.c - link all recompiled modules with stub runtime entry points (step 5 replaces this). */
#include <stdio.h>
#include <stdlib.h>
#include "rt_table.h"
extern const RtFunc rt_table_main[], rt_table_sdk[], rt_table_subsdk0[];
extern const unsigned rt_table_main_count, rt_table_sdk_count, rt_table_subsdk0_count;
uint8_t *g_mem;
void rt_call(Ctx *c, uint64_t t) { fprintf(stderr, "rt_call %#llx\n", (unsigned long long)t); abort(); }
void rt_svc(Ctx *c, uint32_t i) { abort(); }
void rt_trap(Ctx *c, uint64_t p, uint32_t w) { abort(); }
void rt_unimpl(Ctx *c, uint64_t p, const char *t) { abort(); }
uint64_t rt_sysreg_read(Ctx *c, uint32_t s) { return 0; }
void rt_sysreg_write(Ctx *c, uint32_t s, uint64_t v) {}
void rt_sys(Ctx *c, uint64_t p, const char *o, uint64_t a) {}
int main(void) {
    printf("link ok: main %u + sdk %u + subsdk0 %u = %u recompiled functions\n", rt_table_main_count, rt_table_sdk_count,
           rt_table_subsdk0_count, rt_table_main_count + rt_table_sdk_count + rt_table_subsdk0_count);
    return 0;
}
