/* fs.c - fsp-srv: RomFS storage (straight from the NSP) and save-data filesystems backed by host folders
 * (work/save/<kind>/). */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "services.h"

int romfs_read(uint64_t off, uint8_t *dst, uint64_t size);
uint64_t romfs_size(void);

#define DEF(var, nm, ...) static ServiceDef var = {nm, NULL, {__VA_ARGS__, {0, NULL}}}
static uint32_t ok(Service *s, IpcReq *r) { return 0; }
#define FS_PATH_NOT_FOUND      0x202     /* fs (module 2), desc 1 */
#define FS_PATH_ALREADY_EXISTS 0x402     /* desc 2 */
#define FS_TARGET_NOT_FOUND    0x7D402
#define FS_UNEXPECTED          0xE02

/* ---------------------------------------------------------------- IStorage over the RomFS */
static uint32_t st_read(Service *s, IpcReq *r) {
    uint64_t off = RIN(uint64_t, 0), size = RIN(uint64_t, 8);
    if (!r->nb) return FS_UNEXPECTED;
    IpcBuf *b = &r->b[0];
    if (size > b->size) size = b->size;
    if (!romfs_read(off, g_mem + b->addr, size)) return FS_UNEXPECTED;
    return 0;
}
static uint32_t st_size(Service *s, IpcReq *r) { ROUT(uint64_t, 0, romfs_size()); return 0; }
DEF(romfs_storage, "fs:IStorage(romfs)", {0, st_read}, {1, ok}, {2, ok}, {3, ok}, {4, st_size});

/* ---------------------------------------------------------------- host-folder filesystem */
typedef struct HostFs { char root[MAX_PATH]; } HostFs;
typedef struct HostFile { HANDLE h; } HostFile;
typedef struct HostDir { char path[MAX_PATH]; uint32_t filter; uint64_t pos; } HostDir;
static char g_save_root[MAX_PATH];

static void mkdirs(const char *path) {
    char tmp[MAX_PATH]; snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 3; *p; p++) if (*p == '\\' || *p == '/') { char c = *p; *p = 0; CreateDirectoryA(tmp, NULL); *p = c; }
    CreateDirectoryA(tmp, NULL);
}
/* guest path from the X buffer ("/dir/file", may lack a terminator) -> host path under the fs root */
static int host_path(Service *s, IpcReq *r, int which, char *out) {
    HostFs *fs = s->state;
    if (r->nx <= which) return 0;
    char p[0x302] = {0};
    uint64_t n = r->x[which].size < 0x301 ? r->x[which].size : 0x301;
    memcpy(p, g_mem + r->x[which].addr, n); p[n] = 0;
    char *q = p; while (*q == '/') q++;
    snprintf(out, MAX_PATH, "%s\\%s", fs->root, q);
    for (char *c = out; *c; c++) if (*c == '/') *c = '\\';
    size_t len = strlen(out); while (len && out[len - 1] == '\\') out[--len] = 0;
    return 1;
}
static uint32_t attrs(const char *p) { return GetFileAttributesA(p); }
#define EXISTS(a) ((a) != INVALID_FILE_ATTRIBUTES)
#define ISDIR(a)  (EXISTS(a) && ((a) & FILE_ATTRIBUTE_DIRECTORY))

void ktrack_touch(uint64_t addr, uint64_t size);
/* IFile */
static uint32_t f_read(Service *s, IpcReq *r) {
    HostFile *f = s->state; uint64_t off = RIN(uint64_t, 8), size = RIN(uint64_t, 16);
    if (!r->nb) return FS_UNEXPECTED;
    if (size > r->b[0].size) size = r->b[0].size;
    OVERLAPPED ov = {0}; ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    ktrack_touch(r->b[0].addr, size);   /* a kernel-mode write would fail on a write-tracked (read-only) page */
    if (!ReadFile(f->h, g_mem + r->b[0].addr, (DWORD)size, &got, &ov) && GetLastError() != ERROR_HANDLE_EOF) got = 0;
    ROUT(uint64_t, 0, got); return 0;
}
static uint32_t f_write(Service *s, IpcReq *r) {
    HostFile *f = s->state; uint64_t off = RIN(uint64_t, 8), size = RIN(uint64_t, 16);
    if (!r->na) return FS_UNEXPECTED;
    if (size > r->a[0].size) size = r->a[0].size;
    OVERLAPPED ov = {0}; ov.Offset = (DWORD)off; ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD put = 0; WriteFile(f->h, g_mem + r->a[0].addr, (DWORD)size, &put, &ov);
    return 0;
}
static uint32_t f_flush(Service *s, IpcReq *r) { FlushFileBuffers(((HostFile *)s->state)->h); return 0; }
static uint32_t f_set_size(Service *s, IpcReq *r) {
    HostFile *f = s->state; LARGE_INTEGER sz; sz.QuadPart = (LONGLONG)RIN(uint64_t, 0);
    SetFilePointerEx(f->h, sz, NULL, FILE_BEGIN); SetEndOfFile(f->h); return 0;
}
static uint32_t f_get_size(Service *s, IpcReq *r) {
    LARGE_INTEGER sz; GetFileSizeEx(((HostFile *)s->state)->h, &sz); ROUT(uint64_t, 0, (uint64_t)sz.QuadPart); return 0;
}
DEF(fs_file, "fs:IFile", {0, f_read}, {1, f_write}, {2, f_flush}, {3, f_set_size}, {4, f_get_size}, {5, ok});

/* IDirectory: entries of 0x310 bytes {name[0x301], pad[3], u8 type (0 dir / 1 file), pad[3], u64 size} */
static uint32_t d_list(HostDir *d, uint8_t *out, uint64_t cap, uint64_t *count, uint64_t skip) {
    char pat[MAX_PATH + 4]; snprintf(pat, sizeof pat, "%s\\*", d->path);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    uint64_t n = 0, seen = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            int isdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if ((isdir && !(d->filter & 1)) || (!isdir && !(d->filter & 2))) continue;
            if (seen++ < skip) continue;
            if (out) {
                if (n >= cap) break;
                uint8_t *e = out + n * 0x310; memset(e, 0, 0x310);
                snprintf((char *)e, 0x301, "%s", fd.cFileName);
                e[0x304] = isdir ? 0 : 1;
                *(uint64_t *)(e + 0x308) = isdir ? 0 : ((uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow);
            }
            n++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    *count = n; return 0;
}
static uint32_t d_read(Service *s, IpcReq *r) {
    HostDir *d = s->state; uint64_t n = 0;
    if (r->nb) { d_list(d, g_mem + r->b[0].addr, r->b[0].size / 0x310, &n, d->pos); d->pos += n; }
    ROUT(uint64_t, 0, n); return 0;
}
static uint32_t d_count(Service *s, IpcReq *r) { uint64_t n = 0; d_list(s->state, NULL, 0, &n, 0); ROUT(uint64_t, 0, n); return 0; }
DEF(fs_dir, "fs:IDirectory", {0, d_read}, {1, d_count});

/* IFileSystem */
static uint32_t fs_create_file(Service *s, IpcReq *r) {
    char p[MAX_PATH]; if (!host_path(s, r, 0, p)) return FS_UNEXPECTED;
    if (EXISTS(attrs(p))) return FS_PATH_ALREADY_EXISTS;
    HANDLE h = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return FS_PATH_NOT_FOUND;
    LARGE_INTEGER sz; sz.QuadPart = (LONGLONG)RIN(uint64_t, 8);
    SetFilePointerEx(h, sz, NULL, FILE_BEGIN); SetEndOfFile(h); CloseHandle(h);
    return 0;
}
static uint32_t fs_delete_file(Service *s, IpcReq *r) {
    char p[MAX_PATH]; if (!host_path(s, r, 0, p)) return FS_UNEXPECTED;
    return DeleteFileA(p) ? 0 : FS_PATH_NOT_FOUND;
}
static uint32_t fs_create_dir(Service *s, IpcReq *r) {
    char p[MAX_PATH]; if (!host_path(s, r, 0, p)) return FS_UNEXPECTED;
    if (EXISTS(attrs(p))) return FS_PATH_ALREADY_EXISTS;
    return CreateDirectoryA(p, NULL) ? 0 : FS_PATH_NOT_FOUND;
}
static void rmtree(const char *p) {
    char pat[MAX_PATH + 4]; snprintf(pat, sizeof pat, "%s\\*", p);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char c[MAX_PATH]; snprintf(c, sizeof c, "%s\\%s", p, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { rmtree(c); RemoveDirectoryA(c); } else DeleteFileA(c);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
}
static uint32_t fs_delete_dir(Service *s, IpcReq *r) {
    char p[MAX_PATH]; if (!host_path(s, r, 0, p)) return FS_UNEXPECTED;
    return RemoveDirectoryA(p) ? 0 : FS_PATH_NOT_FOUND;
}
static uint32_t fs_delete_dir_rec(Service *s, IpcReq *r) {
    char p[MAX_PATH]; if (!host_path(s, r, 0, p)) return FS_UNEXPECTED;
    if (!ISDIR(attrs(p))) return FS_PATH_NOT_FOUND;
    rmtree(p); RemoveDirectoryA(p); return 0;
}
static uint32_t fs_clean_dir(Service *s, IpcReq *r) {
    char p[MAX_PATH]; if (!host_path(s, r, 0, p)) return FS_UNEXPECTED;
    if (!ISDIR(attrs(p))) return FS_PATH_NOT_FOUND;
    rmtree(p); return 0;
}
static uint32_t fs_rename(Service *s, IpcReq *r) {
    char a[MAX_PATH], b[MAX_PATH];
    if (!host_path(s, r, 0, a) || !host_path(s, r, 1, b)) return FS_UNEXPECTED;
    if (EXISTS(attrs(b))) return FS_PATH_ALREADY_EXISTS;
    return MoveFileA(a, b) ? 0 : FS_PATH_NOT_FOUND;
}
static uint32_t fs_entry_type(Service *s, IpcReq *r) {
    char p[MAX_PATH]; if (!host_path(s, r, 0, p)) return FS_UNEXPECTED;
    uint32_t a = attrs(p);
    if (!EXISTS(a)) return FS_PATH_NOT_FOUND;
    ROUT(uint32_t, 0, ISDIR(a) ? 0 : 1); return 0;
}
static uint32_t fs_open_file(Service *s, IpcReq *r) {
    char p[MAX_PATH]; if (!host_path(s, r, 0, p)) return FS_UNEXPECTED;
    uint32_t mode = RIN(uint32_t, 0);   /* 1 read, 2 write, 4 append */
    uint32_t a = attrs(p);
    if (!EXISTS(a) || ISDIR(a)) return FS_PATH_NOT_FOUND;
    HANDLE h = CreateFileA(p, GENERIC_READ | ((mode & 6) ? GENERIC_WRITE : 0), FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return FS_PATH_NOT_FOUND;
    HostFile *f = calloc(1, sizeof *f); f->h = h;
    Service *o = service_new(fs_file.name, &fs_file); o->state = f; out_obj(r, o); return 0;
}
static uint32_t fs_open_dir(Service *s, IpcReq *r) {
    char p[MAX_PATH]; if (!host_path(s, r, 0, p)) return FS_UNEXPECTED;
    if (!ISDIR(attrs(p))) return FS_PATH_NOT_FOUND;
    HostDir *d = calloc(1, sizeof *d); snprintf(d->path, sizeof d->path, "%s", p); d->filter = RIN(uint32_t, 0);
    Service *o = service_new(fs_dir.name, &fs_dir); o->state = d; out_obj(r, o); return 0;
}
static uint32_t fs_free_space(Service *s, IpcReq *r) { ROUT(uint64_t, 0, 0x4000000); return 0; }   /* 64 MB journal */
static uint32_t fs_timestamp(Service *s, IpcReq *r) { memset(r->out, 0, 0x20); r->out_size = 0x20; return 0; }
DEF(fs_filesystem, "fs:IFileSystem", {0, fs_create_file}, {1, fs_delete_file}, {2, fs_create_dir}, {3, fs_delete_dir},
    {4, fs_delete_dir_rec}, {5, fs_rename}, {6, fs_rename}, {7, fs_entry_type}, {8, fs_open_file}, {9, fs_open_dir},
    {10, ok}, {11, fs_free_space}, {12, fs_free_space}, {13, fs_clean_dir}, {14, fs_timestamp});

static Service *open_host_fs(const char *kind) {
    HostFs *fs = calloc(1, sizeof *fs);
    snprintf(fs->root, sizeof fs->root, "%s\\%s", g_save_root, kind);
    mkdirs(fs->root);
    Service *o = service_new(fs_filesystem.name, &fs_filesystem); o->state = fs;
    return o;
}

/* ---------------------------------------------------------------- DLC (add-on content)
 * tools/aoc_cfg.py writes the decrypted RomFS of each DLC as <work>/aoc/<title id>.romfs (a few hundred bytes each).
 * aoc:u lists them by index (title id - 0x01006A800016F000) and fsp-srv OpenDataStorageByDataId serves them. */
#define AOC_BASE 0x01006A800016F000ull
#define AOC_MAX  2000
typedef struct Aoc { uint64_t tid; uint8_t *data; uint64_t size; } Aoc;
static Aoc g_aoc[256]; static int g_naoc;
static char g_aoc_dir[MAX_PATH];
static void aoc_scan(void) {
    char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s\\*.romfs", g_aoc_dir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) { klog("aoc: no DLC in %s (run tools/aoc_cfg.py)", g_aoc_dir); return; }
    do {
        uint64_t tid = strtoull(fd.cFileName, NULL, 16);
        if (tid <= AOC_BASE || tid - AOC_BASE >= AOC_MAX || g_naoc >= 256) continue;
        char p[MAX_PATH]; snprintf(p, sizeof p, "%s\\%s", g_aoc_dir, fd.cFileName);
        FILE *f = fopen(p, "rb"); if (!f) continue;
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t *d = n > 0 ? malloc((size_t)n) : NULL;
        if (d && fread(d, 1, (size_t)n, f) == (size_t)n) { int k = g_naoc++; while (k && g_aoc[k - 1].tid > tid) { g_aoc[k] = g_aoc[k - 1]; k--; }
                                                          g_aoc[k] = (Aoc){tid, d, (uint64_t)n}; }
        else free(d);
        fclose(f);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    klog("aoc: %d DLC installed (from %s)", g_naoc, g_aoc_dir);
}
static uint32_t aoc_count(Service *s, IpcReq *r) { ROUT(uint32_t, 0, (uint32_t)g_naoc); return 0; }
/* ListAddOnContent(u32 offset, u32 count, pid) -> u32 count, B buffer of u32 indices */
static uint32_t aoc_list(Service *s, IpcReq *r) {
    uint32_t off = RIN(uint32_t, 0), want = RIN(uint32_t, 4), n = 0;
    uint32_t cap = r->nb ? (uint32_t)(r->b[0].size / 4) : 0; if (want > cap) want = cap;
    for (int i = (int)off; i < g_naoc && n < want; i++, n++) WR32(r->b[0].addr + 4 * n, (uint32_t)(g_aoc[i].tid - AOC_BASE));
    ROUT(uint32_t, 0, n);
    static int logged; if (logged++ < 4) klog("aoc: ListAddOnContent(offset %u, count %u) -> %u", off, RIN(uint32_t, 4), n);
    return 0;
}
static uint32_t aoc_base_id(Service *s, IpcReq *r) { ROUT(uint64_t, 0, AOC_BASE); return 0; }
static uint32_t aoc_event(Service *s, IpcReq *r) { out_copy(r, event_create("aoc list changed", 0)); return 0; }
DEF(aoc_def, "aoc:u", {0, aoc_count}, {1, aoc_list}, {2, aoc_count}, {3, aoc_list}, {4, aoc_base_id}, {5, aoc_base_id},
    {6, ok}, {7, ok}, {8, aoc_event}, {9, ok}, {10, aoc_event}, {11, ok}, {12, ok}, {13, ok});

static uint32_t aoc_st_read(Service *s, IpcReq *r) {
    const Aoc *a = s->state; uint64_t off = RIN(uint64_t, 0), size = RIN(uint64_t, 8);
    if (!r->nb) return FS_UNEXPECTED;
    if (size > r->b[0].size) size = r->b[0].size;
    if (off > a->size) off = a->size;
    uint64_t n = a->size - off < size ? a->size - off : size;
    memcpy(g_mem + r->b[0].addr, a->data + off, n);
    if (n < size) memset(g_mem + r->b[0].addr + n, 0, size - n);
    return 0;
}
static uint32_t aoc_st_size(Service *s, IpcReq *r) { ROUT(uint64_t, 0, ((const Aoc *)s->state)->size); return 0; }
DEF(aoc_storage, "fs:IStorage(aoc)", {0, aoc_st_read}, {1, ok}, {2, ok}, {3, ok}, {4, aoc_st_size});

/* ---------------------------------------------------------------- fsp-srv */
static uint32_t fsp_access_log_mode(Service *s, IpcReq *r) { ROUT(uint32_t, 0, 0); return 0; }
static uint32_t fsp_open_romfs(Service *s, IpcReq *r) {
    klog("fsp-srv: OpenDataStorageByCurrentProcess -> RomFS (%llu bytes)", (unsigned long long)romfs_size());
    out_obj(r, service_new(romfs_storage.name, &romfs_storage)); return 0;
}
static uint32_t fsp_no_patch(Service *s, IpcReq *r) { return FS_TARGET_NOT_FOUND; }   /* v0: no update installed */
/* OpenDataStorageByDataId(u8 storage id, u64 data id): a DLC's RomFS */
static uint32_t fsp_open_data(Service *s, IpcReq *r) {
    uint64_t id = RIN(uint64_t, 8);
    for (int i = 0; i < g_naoc; i++)
        if (g_aoc[i].tid == id) {
            static int logged; if (logged++ < 8) klog("fsp-srv: OpenDataStorageByDataId(%016llx) -> DLC RomFS (%llu bytes)", (unsigned long long)id, (unsigned long long)g_aoc[i].size);
            Service *o = service_new(aoc_storage.name, &aoc_storage); o->state = &g_aoc[i]; out_obj(r, o); return 0;
        }
    klog("fsp-srv: OpenDataStorageByDataId(%016llx, storage %u): not installed", (unsigned long long)id, RIN(uint8_t, 0));
    return FS_TARGET_NOT_FOUND;
}
/* OpenSaveDataFileSystem(u8 space, SaveDataAttribute {u64 program id, uid[16], u64 system save id, u8 type, ...}) */
static uint32_t fsp_open_save(Service *s, IpcReq *r) {
    uint8_t type = RIN(uint8_t, 8 + 0x20);
    const char *kind = type == 1 ? "user" : type == 3 ? "device" : type == 2 ? "bcat" : type == 4 ? "temporary" : "other";
    klog("fsp-srv: OpenSaveDataFileSystem(type %u) -> work/save/%s", type, kind);
    out_obj(r, open_host_fs(kind)); return 0;
}
static uint32_t fsp_create_save(Service *s, IpcReq *r) { return 0; }
DEF(fsp_def, "fsp-srv", {1, ok}, {22, fsp_create_save}, {23, fsp_create_save}, {51, fsp_open_save}, {52, fsp_open_save},
    {53, fsp_open_save}, {200, fsp_open_romfs}, {202, fsp_open_data}, {203, fsp_no_patch}, {1005, fsp_access_log_mode}, {1006, ok});

void fs_register(void) {
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *sl = strrchr(exe, '\\'); if (sl) *sl = 0;
    snprintf(g_save_root, sizeof g_save_root, "%s\\..\\save", exe);
    { const char *e = getenv("SSBU_SAVE_DIR"); if (e && *e) snprintf(g_save_root, sizeof g_save_root, "%s", e); }   /* a second player on the same PC */
    mkdirs(g_save_root);
    snprintf(g_aoc_dir, sizeof g_aoc_dir, "%s\\..\\aoc", exe);
    aoc_scan();
    service_register(&fsp_def);
    service_register(&aoc_def);
}
