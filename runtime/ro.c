/* ro.c - ldr:ro (dynamic NRO modules).
 * Every NRO gets a fixed load address (slot) keyed by its module id, persisted in work/nro/layout.txt, so code
 * recompiled for that address matches on every run. The first time an NRO is seen its image is saved to
 * work/nro/<module id>.nro for the offline recompiler (tools/nro_import.py). nn::ro in the sdk does the
 * relocation/symbol resolution itself once the image is mapped. */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "services.h"

#define DEF(var, nm, ...) static ServiceDef var = {nm, NULL, {__VA_ARGS__, {0, NULL}}}
static uint32_t ok(Service *s, IpcReq *r) { return 0; }

#define NRO_REGION 0x5000000000ULL
#define NRO_SLOT   0x0010000000ULL     /* 256 MB per module */
#define MAX_NRO    256

static char g_dir[MAX_PATH], g_layout[MAX_PATH];
static char g_ids[MAX_NRO][65]; static int g_nids;
static SRWLOCK g_lock = SRWLOCK_INIT;

/* slots are recorded as one small file per module (<module id>.slot) that is created once and never modified;
 * appending to a shared file was refused by Windows' folder protection for this executable */
static void layout_add(const char *id, int slot) {
    if (slot >= 0 && slot < MAX_NRO) { snprintf(g_ids[slot], 65, "%s", id); if (slot >= g_nids) g_nids = slot + 1; }
}
static void layout_load(void) {
    FILE *f = fopen(g_layout, "r");          /* legacy list from earlier runs */
    if (f) { char id[80]; int slot; while (fscanf(f, "%79s %d", id, &slot) == 2) layout_add(id, slot); fclose(f); }
    char pat[MAX_PATH + 8]; snprintf(pat, sizeof pat, "%s/*.slot", g_dir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        char p[MAX_PATH + 80]; snprintf(p, sizeof p, "%s/%s", g_dir, fd.cFileName);
        FILE *s = fopen(p, "r"); int slot = -1;
        if (s) { if (fscanf(s, "%d", &slot) != 1) slot = -1; fclose(s); }
        char id[80]; snprintf(id, sizeof id, "%s", fd.cFileName); char *dot = strrchr(id, '.'); if (dot) *dot = 0;
        layout_add(id, slot);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
static int slot_for(const char *id, int *is_new) {
    for (int i = 0; i < g_nids; i++) if (!strcmp(g_ids[i], id)) { *is_new = 0; return i; }
    if (g_nids >= MAX_NRO) kpanic("ro: too many NRO modules");
    int s = g_nids++; snprintf(g_ids[s], 65, "%s", id); *is_new = 1;
    char p[MAX_PATH + 80]; snprintf(p, sizeof p, "%s/%s.slot", g_dir, id);
    FILE *f = fopen(p, "w");
    if (f) { fprintf(f, "%d\n", s); fclose(f); }
    else klog("ro: cannot record slot %d for %s", s, id);
    return s;
}

int rt_has_function(uint64_t addr);

/* LoadNro(pid, u64 nro_address, u64 nro_size, u64 bss_address, u64 bss_size) -> u64 loaded address */
static uint32_t ro_load_nro(Service *s, IpcReq *r) {
    uint64_t src = RIN(uint64_t, 8), size = RIN(uint64_t, 0x10), bss = RIN(uint64_t, 0x20);
    uint8_t *img = g_mem + src;
    if (memcmp(img + 0x10, "NRO0", 4)) { klog("ro: LoadNro at %#llx is not an NRO", (unsigned long long)src); return 0xA09; }
    char id[65]; for (int i = 0; i < 32; i++) snprintf(id + 2 * i, 3, "%02x", img[0x40 + i]);
    AcquireSRWLockExclusive(&g_lock);
    int is_new; int slot = slot_for(id, &is_new);
    ReleaseSRWLockExclusive(&g_lock);
    uint64_t base = NRO_REGION + NRO_SLOT * (uint64_t)slot;
    char path[MAX_PATH + 80]; snprintf(path, sizeof path, "%s\\%s.nro", g_dir, id);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        FILE *f = fopen(path, "wb"); if (f) { fwrite(img, 1, (size_t)size, f); fclose(f); }
        klog("ro: NEW module %s (%llu KB) saved for the recompiler", id, (unsigned long long)(size >> 10));
    }
    uint64_t text_off = *(uint32_t *)(img + 0x20);
    /* like the kernel: text = module code (R-X), rodata = module code (R--), data + bss = module code data (RW-).
     * nn::ro::detail::GetExceptionInfo walks these regions (state 8 / 9, permissions) to find a module's
     * .eh_frame_hdr when a C++ exception is thrown. */
    uint32_t ro_off = *(uint32_t *)(img + 0x28), data_off = *(uint32_t *)(img + 0x30);
    uint64_t total = (size + bss + 0xFFF) & ~0xFFFULL;
    mem_map(base, total, 9 /* module code data */, PERM_RW, 1);
    memcpy(g_mem + base, img, (size_t)size);
    mem_map(base, ro_off, 8 /* module code */, PERM_RX, 0);
    mem_map(base + ro_off, data_off - ro_off, 8, PERM_R, 0);
    memset(g_mem + base + size, 0, (size_t)bss);
    int ready = 0;   /* any recompiled function inside the module's text means it was built for this slot */
    for (uint64_t a = base + text_off; a < base + text_off + 0x4000 && !ready; a += 4) ready = rt_has_function(a);
    klog("ro: LoadNro module %s -> slot %d at %#llx (%s)", id, slot, (unsigned long long)base,
         ready ? "recompiled" : "NOT RECOMPILED YET: run tools/nro_import.py and rebuild");
    ROUT(uint64_t, 0, base);
    return 0;
}
static uint32_t ro_unload_nro(Service *s, IpcReq *r) {
    uint64_t base = RIN(uint64_t, 8);
    klog("ro: UnloadNro %#llx", (unsigned long long)base);
    return 0;
}
DEF(ldr_ro_def, "ldr:ro", {0, ro_load_nro}, {1, ro_unload_nro}, {2, ok}, {3, ok}, {4, ok}, {10, ok});
static ServiceDef ro1_def;

void ro_register(void) {
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *sl = strrchr(exe, '\\'); if (sl) *sl = 0;
    snprintf(g_dir, sizeof g_dir, "%s\\..\\nro", exe);
    CreateDirectoryA(g_dir, NULL);
    snprintf(g_layout, sizeof g_layout, "%s\\layout.txt", g_dir);
    layout_load();
    service_register(&ldr_ro_def);
    ro1_def = ldr_ro_def; ro1_def.name = "ro:1"; service_register(&ro1_def);
}
