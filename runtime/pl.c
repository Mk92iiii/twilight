/* pl.c - pl:u (shared system fonts).
 *
 * On the console the six system fonts live in a 0x1100000-byte shared memory block, one after another, each as
 * an 8-byte header followed by the TTF data: header word 0 read big-endian = 0x7f9a0218, word 1 read big-endian
 * = size ^ key (key = 0x7f9a0218 ^ 0x36f81a1e). The fonts belong to the console firmware, which we do not have,
 * so the block is filled with TrueType fonts from the Windows installation instead (read at start-up, never
 * redistributed). Games wait for GetLoadState == 1 (loaded) before using them. */
#include <string.h>
#include <stdlib.h>
#include "services.h"

#define SHARED_FONT_MEM_SIZE 0x1100000
#define FONT_RESULT 0x7f9a0218u
#define FONT_MAGIC  0x36f81a1eu

static uint32_t g_font_shmem;
static uint32_t g_font_off[6], g_font_size[6];
static int g_nfonts;

static void put_be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static void fonts_build(void) {
    if (g_font_shmem) return;
    g_font_shmem = shmem_create("pl:u fonts", SHARED_FONT_MEM_SIZE);
    KObject *o = handle_get(g_font_shmem);
    uint8_t *mem = o->shmem->host;
    /* Standard, ChineseSimplified, ExtChineseSimplified, ChineseTraditional, Korean, NintendoExtended */
    /* text font: SSBU_FONT (a file of Windows\Fonts, chosen in the launcher), Segoe UI by default, Arial if missing */
    char windir[MAX_PATH]; GetWindowsDirectoryA(windir, sizeof windir);
    const char *text = getenv("SSBU_FONT");
    if (!text || !*text || strchr(text, '\\') || strchr(text, '/')) text = "segoeui.ttf";
    { char t[MAX_PATH + 64]; snprintf(t, sizeof t, "%s\\Fonts\\%s", windir, text); if (GetFileAttributesA(t) == INVALID_FILE_ATTRIBUTES) text = "arial.ttf"; }
    const char *files[6] = {text, text, text, text, text, "seguisym.ttf"};
    uint32_t off = 0;
    const uint32_t key = FONT_RESULT ^ FONT_MAGIC;
    for (int i = 0; i < 6; i++) {
        char path[MAX_PATH + 32]; snprintf(path, sizeof path, "%s\\Fonts\\%s", windir, files[i]);
        if (i == 5) {   /* symbol font without letters (tools/make_symbol_font.py), so letters come from the text fonts */
            char exe[MAX_PATH], alt[MAX_PATH + 64]; GetModuleFileNameA(NULL, exe, MAX_PATH);
            char *sl = strrchr(exe, '\\'); if (sl) *sl = 0;
            snprintf(alt, sizeof alt, "%s\\..\\fonts\\symbols.ttf", exe);
            if (GetFileAttributesA(alt) != INVALID_FILE_ATTRIBUTES) snprintf(path, sizeof path, "%s", alt);
        }
        FILE *f = fopen(path, "rb");
        uint32_t size = 0;
        if (f) { fseek(f, 0, SEEK_END); size = (uint32_t)ftell(f); fseek(f, 0, SEEK_SET); }
        if (!f || off + 8 + size > SHARED_FONT_MEM_SIZE) {
            klog("pl: font %d (%s) unavailable", i, path); if (f) fclose(f);
            g_font_off[i] = off + 8; g_font_size[i] = 0; continue;
        }
        put_be32(mem + off, FONT_RESULT);
        put_be32(mem + off + 4, size ^ key);
        fread(mem + off + 8, 1, size, f); fclose(f);
        g_font_off[i] = off + 8; g_font_size[i] = size;
        off += 8 + size;
        off = (off + 3) & ~3u;
    }
    g_nfonts = 6;
    klog("pl: shared fonts built from %s\\Fonts (%u bytes)", windir, off);
}

static uint32_t pl_request_load(Service *s, IpcReq *r) { fonts_build(); return 0; }
static uint32_t pl_get_load_state(Service *s, IpcReq *r) { fonts_build(); ROUT(uint32_t, 0, 1); return 0; }
static uint32_t pl_get_size(Service *s, IpcReq *r) {
    fonts_build(); uint32_t t = RIN(uint32_t, 0); ROUT(uint32_t, 0, t < 6 ? g_font_size[t] : 0); return 0;
}
static uint32_t pl_get_offset(Service *s, IpcReq *r) {
    fonts_build(); uint32_t t = RIN(uint32_t, 0); ROUT(uint32_t, 0, t < 6 ? g_font_off[t] : 0); return 0;
}
static uint32_t pl_get_handle(Service *s, IpcReq *r) { fonts_build(); out_copy(r, g_font_shmem); return 0; }
static void write_u32s(IpcReq *r, int idx, const uint32_t *v, int n) {
    IpcBuf *b = idx < r->nb ? &r->b[idx] : (idx < r->nc ? &r->c[idx] : NULL);
    if (!b || !b->addr) return;
    uint64_t cnt = b->size / 4; if (cnt > (uint64_t)n) cnt = n;
    memcpy(g_mem + b->addr, v, cnt * 4);
}
static uint32_t pl_get_in_order(Service *s, IpcReq *r) {   /* (language code) -> loaded, count; buffers: codes, offsets, sizes */
    fonts_build();
    uint32_t codes[6] = {0, 1, 2, 3, 4, 5};
    write_u32s(r, 0, codes, 6); write_u32s(r, 1, g_font_off, 6); write_u32s(r, 2, g_font_size, 6);
    ROUT(uint8_t, 0, 1); ROUT(uint32_t, 4, 6);
    return 0;
}

static ServiceDef pl_u_def = {"pl:u", NULL, {{0, pl_request_load}, {1, pl_get_load_state}, {2, pl_get_size}, {3, pl_get_offset},
                                            {4, pl_get_handle}, {5, pl_get_in_order}, {0, NULL}}};
static ServiceDef pl_s_def;
void pl_register(void) {
    service_register(&pl_u_def);
    pl_s_def = pl_u_def; pl_s_def.name = "pl:s"; service_register(&pl_s_def);
}

/* ---------------------------------------------------------------- game text font substitution
   tools/patches/sdk.txt hooks nn::fontll::ScalableFontEngine::LoadFont (every font of the game's text engine is
   loaded there) and calls font_override with the font data. When SSBU_GAME_FONT names a TrueType file, the text
   fonts are replaced by it; the symbol/icon fonts (button glyphs, ...) are kept. Every loaded font is logged. */
uint64_t guest_readable(uint64_t addr, uint64_t len);
void mem_map(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm, int commit);
#define GAME_FONT_VA 0x7800000000ULL       /* free guest range for the substitute fonts (text, then titles) */
#define TITLE_FONT_VA 0x7804000000ULL
static uint64_t g_game_font = (uint64_t)-1;  /* text font (the shared system fonts: running text) */
static uint64_t g_game_font_size;
static uint64_t g_title_font, g_title_font_size;   /* display font (the game's bold Rodin: titles, headings) */
uint64_t font_override_size(void) { return g_game_font_size; }

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
/* family name (name id 1) of an sfnt font, ASCII; "" if not a plain TrueType/OpenType file */
static void sfnt_name(uint64_t a, char *out, int max, uint32_t want) {
    out[0] = 0;
    if (guest_readable(a, 12) < 12) return;
    const uint8_t *p = g_mem + a;
    uint32_t tag = be32(p);
    if (tag != 0x00010000 && tag != 0x4F54544F && tag != 0x74727565) return;   /* 1.0, "OTTO", "true" */
    uint32_t n = be16(p + 4);
    if (n > 64 || guest_readable(a, 12 + n * 16) < 12 + n * 16) return;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *r = p + 12 + i * 16;
        if (be32(r) != 0x6E616D65) continue;                                  /* "name" */
        uint32_t off = be32(r + 8), len = be32(r + 12);
        if (len > 0x100000 || guest_readable(a + off, len) < len) return;
        const uint8_t *t = p + off;
        uint32_t count = be16(t + 2), sto = be16(t + 4);
        for (uint32_t k = 0; k < count && 6 + k * 12 + 12 <= len; k++) {
            const uint8_t *e = t + 6 + k * 12;
            uint32_t plat = be16(e), nid = be16(e + 6), sl = be16(e + 8), so = be16(e + 10);
            if (nid != want || sto + so + sl > len) continue;
            const uint8_t *str = t + sto + so; int o = 0;
            if (plat == 3 || plat == 0) { for (uint32_t j = 1; j < sl && o < max - 1; j += 2) out[o++] = str[j] >= 32 && str[j] < 127 ? (char)str[j] : '?'; }
            else { for (uint32_t j = 0; j < sl && o < max - 1; j++) out[o++] = str[j] >= 32 && str[j] < 127 ? (char)str[j] : '?'; }
            out[o] = 0;
            return;
        }
        return;
    }
}
static void sfnt_family(uint64_t a, char *out, int max) { sfnt_name(a, out, max, 1); }
static uint64_t font_file_load(const char *path, uint64_t va, uint64_t *size_out) {
    FILE *f = fopen(path, "rb");
    if (!f) { klog("pl: game font %s not found", path); return 0; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 60 << 20) { fclose(f); return 0; }
    uint64_t size = ((uint64_t)n + 0xFFFF) & ~0xFFFFULL;
    mem_map(va, size, 5 /* MT_HEAP */, 3 /* RW */, 1);
    fread(g_mem + va, 1, (size_t)n, f); fclose(f);
    *size_out = (uint64_t)n;
    char fam[64]; sfnt_family(va, fam, sizeof fam);
    klog("pl: game font %s loaded (%ld bytes, family \"%s\")", path, n, fam);
    return va;
}
static uint64_t game_font_load(void) {
    /* SSBU_GAME_FONT: text font file (default Montserrat Medium), "none" keeps the game's fonts.
       SSBU_GAME_FONT_TITLE: titles/numbers font file (default Rajdhani Bold when the text font is the default one,
       else the text font). Both default fonts are in tools/third_party/fonts (OFL). */
    const char *path = getenv("SSBU_GAME_FONT"), *tpath = getenv("SSBU_GAME_FONT_TITLE");
    char def[MAX_PATH + 96], tdef[MAX_PATH + 96], exe[MAX_PATH];
    if (path && !strcmp(path, "none")) return 0;
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *sl = strrchr(exe, '\\'); if (sl) *sl = 0;
    int dflt = !path || !*path;
    if (dflt) {
        snprintf(def, sizeof def, "%s\\..\\..\\tools\\third_party\\fonts\\montserrat\\Montserrat-Medium.ttf", exe);
        path = def;
    }
    if (!tpath || !*tpath) {
        if (dflt) { snprintf(tdef, sizeof tdef, "%s\\..\\..\\tools\\third_party\\fonts\\rajdhani\\Rajdhani-Bold.ttf", exe); tpath = tdef; }
        else tpath = NULL;
    }
    uint64_t r = font_file_load(path, GAME_FONT_VA, &g_game_font_size);
    if (r && tpath) g_title_font = font_file_load(tpath, TITLE_FONT_VA, &g_title_font_size);
    if (!g_title_font) { g_title_font = r; g_title_font_size = g_game_font_size; }
    return r;
}
/* hook at the iType loader entry: fonts given by path are logged too, and can be turned into memory fonts */
typedef struct Ctx Ctx;
uint64_t font_override(uint64_t data);
#include "recomp.h"
void font_override_ctx(Ctx *c) {
    uint64_t path = c->x[1], data = c->x[2];
    char p[128] = {0};
    if (path && guest_readable(path, 1)) { for (int i = 0; i < 127 && guest_readable(path + i, 1) && g_mem[path + i]; i++) p[i] = (char)g_mem[path + i]; }
    if (!data) {
        static int nlog;
        if (nlog++ < 64) klog("pl: font by path \"%s\" index %u", p, (unsigned)c->x[3]);
        if (g_game_font == (uint64_t)-1) g_game_font = game_font_load();
        /* text fonts by path (the game's own fonts): load the substitute from memory instead */
        if (g_game_font && !strstr(p, "ext") && !strstr(p, "Ext") && !strstr(p, "icon") && !strstr(p, "symbol")) {
            klog("pl: font by path \"%s\" -> replaced", p);
            c->x[1] = 0; c->x[2] = g_game_font; c->x[4] = 0; c->x[5] = 0;   /* offset 0, length 0 = whole font, as FSS_add_font */
        }
        return;
    }
    uint64_t d = data + (uint32_t)c->x[4], r = font_override(d);
    if (r != d) { c->x[2] = r; c->x[4] = 0; if ((uint32_t)c->x[5]) c->x[5] = r == g_title_font ? g_title_font_size : g_game_font_size; }
}
uint64_t font_override(uint64_t data) {
    static volatile LONG lock;
    while (InterlockedExchange(&lock, 1)) Sleep(0);
    if (g_game_font == (uint64_t)-1) g_game_font = game_font_load();
    char fam[64], full[96]; sfnt_family(data, fam, sizeof fam); sfnt_name(data, full, sizeof full, 4);
    /* icon/symbol fonts stay: their glyphs are pictures (buttons, arrows), not letters */
    /* the symbol font (pl:u slot 5) stays: it holds the icons, and has no letters (tools/make_symbol_font.py) */
    int symbol = !fam[0] || strstr(fam, "Symbol") != NULL;
    /* the game's bold display font (nintendoP_RodinNTLG-EB: titles, mode names, headings) -> title font;
       the shared system fonts (running text) and the game's other fonts -> text font */
    int title = strstr(fam, "Rodin") != NULL;
    uint64_t r = (g_game_font && !symbol) ? (title ? g_title_font : g_game_font) : data;
    static int nlog;
    if (nlog++ < 64) klog("pl: LoadFont data %#llx family \"%s\" (%s)%s", (unsigned long long)data, fam, full,
                          r == data ? "" : r == g_title_font && g_title_font != g_game_font ? " -> title font" : " -> text font");
    InterlockedExchange(&lock, 0);
    return r;
}

/* probe at the entry of a font-parsing function of the game (tools/patches/main.txt): log font arguments */
void font_probe(Ctx *c, uint64_t fn) {
    static int nlog;
    for (int i = 0; i < 4; i++) {
        uint64_t a = c->x[i];
        if (a < 0x1000 || guest_readable(a, 4) < 4) continue;
        uint32_t tag = be32(g_mem + a);
        if (tag != 0x00010000 && tag != 0x4F54544F && tag != 0x74727565 && tag != 0x74746366) continue;
        char fam[64]; sfnt_family(a, fam, sizeof fam);
        if (nlog++ < 200) klog("pl: font probe %#llx: x%d = %#llx (%08x) family \"%s\"", (unsigned long long)fn, i, (unsigned long long)a, tag, fam);
    }
}
void font_result(uint64_t r, uint64_t where) {
    static int n;
    if (n++ < 100) klog("pl: font loader at %#llx returned %#llx", (unsigned long long)where, (unsigned long long)r);
}
/* SSBU_GAME_FONT_SCALE (percent, default 100 = no change): enlarge the glyph scale of the text engine */
void font_scale_ctx(Ctx *c) {
    static int pct = -1;
    if (pct < 0) {
        const char *e = getenv("SSBU_GAME_FONT_SCALE");
        if (g_game_font == (uint64_t)-1) g_game_font = game_font_load();
        pct = e && *e ? atoi(e) : 100;
        if (pct < 50 || pct > 300) pct = 100;
    }
    if (pct == 100 || !g_game_font || g_game_font == (uint64_t)-1) return;
    for (int i = 1; i <= 4; i++) c->x[i] = (uint32_t)(int32_t)((int64_t)(int32_t)c->x[i] * pct / 100);
}
