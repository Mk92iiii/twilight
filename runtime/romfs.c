/* romfs.c - serve the game's RomFS straight out of the NSP, decrypting AES-128-CTR on the fly.
 * Parameters come from work/romfs.cfg (written by tools/romfs_cfg.py).
 * Update mode (cfg written by tools/romfs_patch_cfg.py, has "patch_tables"): the RomFS is a BKTR patch, i.e. an
 * indirect table mapping virtual ranges to the base game's RomFS section (storage 0) or to the update's section
 * (storage 1); the update's section is AES-CTR with a per-range generation in the counter (AesCtrEx table). */
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel.h"

typedef struct { HANDLE h; uint64_t nca_off, sec_off; uint8_t ctr_hi[8], key[16]; BCRYPT_KEY_HANDLE aes; } Src;
typedef struct { uint64_t virt, phys; uint32_t storage, pad; } IndEnt;
typedef struct { uint64_t off; uint32_t gen, enc; } CtrEnt;

static Src g_base, g_patch;
static int g_patched;
static uint64_t g_data_off, g_data_size;    /* plain mode: data_offset is a position in the NCA; patched: virtual */
static IndEnt *g_ind; static uint32_t g_nind;
static CtrEnt *g_ctr; static uint32_t g_nctr;

static int hexbytes(const char *s, uint8_t *out, int n) {
    for (int i = 0; i < n; i++) { unsigned v; if (sscanf(s + 2 * i, "%2x", &v) != 1) return 0; out[i] = (uint8_t)v; }
    return 1;
}

static int src_open(Src *s, const char *path) {
    s->h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, NULL);
    if (s->h == INVALID_HANDLE_VALUE) { klog("romfs: cannot open %s", path); return 0; }
    BCRYPT_ALG_HANDLE alg;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, NULL, 0) ||
        BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0) ||
        BCryptGenerateSymmetricKey(alg, &s->aes, NULL, 0, s->key, 16, 0))
        kpanic("romfs: BCrypt AES init failed");
    return 1;
}

int romfs_init(const char *cfg_path) {
    FILE *f = fopen(cfg_path, "r");
    if (!f) { klog("romfs: no config at %s (run tools/romfs_cfg.py)", cfg_path); return 0; }
    char line[1024], nsp[MAX_PATH] = {0}, pnsp[MAX_PATH] = {0}, tables[MAX_PATH] = {0};
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "nsp ", 4)) snprintf(nsp, sizeof nsp, "%s", line + 4);
        else if (!strncmp(line, "nca_offset ", 11)) g_base.nca_off = strtoull(line + 11, NULL, 16);
        else if (!strncmp(line, "base_section_offset ", 20)) g_base.sec_off = strtoull(line + 20, NULL, 16);
        else if (!strncmp(line, "data_offset ", 12)) g_data_off = strtoull(line + 12, NULL, 16);
        else if (!strncmp(line, "data_size ", 10)) g_data_size = strtoull(line + 10, NULL, 16);
        else if (!strncmp(line, "ctr_hi ", 7)) hexbytes(line + 7, g_base.ctr_hi, 8);
        else if (!strncmp(line, "key ", 4)) hexbytes(line + 4, g_base.key, 16);
        else if (!strncmp(line, "patch_nsp ", 10)) snprintf(pnsp, sizeof pnsp, "%s", line + 10);
        else if (!strncmp(line, "patch_nca_offset ", 17)) g_patch.nca_off = strtoull(line + 17, NULL, 16);
        else if (!strncmp(line, "patch_section_offset ", 21)) g_patch.sec_off = strtoull(line + 21, NULL, 16);
        else if (!strncmp(line, "patch_ctr_hi ", 13)) hexbytes(line + 13, g_patch.ctr_hi, 8);
        else if (!strncmp(line, "patch_key ", 10)) hexbytes(line + 10, g_patch.key, 16);
        else if (!strncmp(line, "patch_tables ", 13)) snprintf(tables, sizeof tables, "%s", line + 13);
    }
    fclose(f);
    if (!src_open(&g_base, nsp)) return 0;
    if (tables[0]) {
        FILE *t = fopen(tables, "rb");
        uint32_t n[2];
        if (!t || fread(n, 4, 2, t) != 2) { klog("romfs: cannot read %s", tables); if (t) fclose(t); return 0; }
        g_nind = n[0]; g_nctr = n[1];
        g_ind = malloc(sizeof(IndEnt) * g_nind); g_ctr = malloc(sizeof(CtrEnt) * g_nctr);
        int ok = fread(g_ind, sizeof(IndEnt), g_nind, t) == g_nind && fread(g_ctr, sizeof(CtrEnt), g_nctr, t) == g_nctr;
        fclose(t);
        if (!ok || !g_nind || !g_nctr) { klog("romfs: truncated %s", tables); return 0; }
        if (!src_open(&g_patch, pnsp)) return 0;
        g_patched = 1;
        klog("romfs: %.2f GB patched RomFS (%u indirect + %u AesCtrEx entries) from %s + %s",
             g_data_size / 1073741824.0, g_nind, g_nctr, nsp, pnsp);
    } else
        klog("romfs: %.2f GB served from %s", g_data_size / 1073741824.0, nsp);
    return 1;
}

uint64_t romfs_size(void) { return g_data_size; }

/* decrypt `size` bytes at `nca_pos` (position inside the NCA, drives the counter) of source s; ctr_hi given */
static int ctr_read(Src *s, uint64_t nca_pos, uint8_t *dst, uint64_t size, const uint8_t *ctr_hi, int encrypted) {
    while (size) {
        uint64_t chunk = size > (8u << 20) ? (8u << 20) : size;
        uint64_t a0 = nca_pos & ~15ULL, pad = nca_pos - a0;
        uint64_t n = (pad + chunk + 15) & ~15ULL;
        uint8_t *buf = malloc(n * 2);
        uint8_t *ks = buf + n;
        OVERLAPPED ov = {0}; uint64_t fpos = s->nca_off + a0;
        ov.Offset = (DWORD)fpos; ov.OffsetHigh = (DWORD)(fpos >> 32);
        DWORD got = 0;
        if (!ReadFile(s->h, buf, (DWORD)n, &got, &ov) || got < n) { free(buf); klog("romfs: read failed at NCA+%#llx", (unsigned long long)nca_pos); return 0; }
        if (encrypted) {
            /* keystream = AES(ctr_hi || be64(block index)) */
            uint64_t blk = a0 >> 4;
            for (uint64_t i = 0; i < n / 16; i++) {
                memcpy(ks + 16 * i, ctr_hi, 8);
                uint64_t b = blk + i;
                for (int k = 0; k < 8; k++) ks[16 * i + 8 + k] = (uint8_t)(b >> (56 - 8 * k));
            }
            ULONG outlen;
            if (BCryptEncrypt(s->aes, ks, (ULONG)n, NULL, NULL, 0, ks, (ULONG)n, &outlen, 0)) kpanic("romfs: AES failed");
            for (uint64_t i = 0; i < n; i++) buf[i] ^= ks[i];
        }
        memcpy(dst, buf + pad, chunk);
        free(buf);
        dst += chunk; nca_pos += chunk; size -= chunk;
    }
    return 1;
}

/* read from the update's section at `phys`, splitting on AesCtrEx ranges (generation goes into counter bytes 4..7) */
static int patch_read(uint64_t phys, uint8_t *dst, uint64_t size) {
    while (size) {
        uint32_t lo = 0, hi = g_nctr;                  /* last entry with off <= phys */
        while (hi - lo > 1) { uint32_t m = (lo + hi) / 2; if (g_ctr[m].off <= phys) lo = m; else hi = m; }
        uint64_t end = lo + 1 < g_nctr ? g_ctr[lo + 1].off : ~0ULL;
        uint64_t take = size < end - phys ? size : end - phys;
        uint8_t ctr[8];
        memcpy(ctr, g_patch.ctr_hi, 4);
        for (int k = 0; k < 4; k++) ctr[4 + k] = (uint8_t)(g_ctr[lo].gen >> (24 - 8 * k));
        if (!ctr_read(&g_patch, g_patch.sec_off + phys, dst, take, ctr, g_ctr[lo].enc)) return 0;
        dst += take; phys += take; size -= take;
    }
    return 1;
}

/* read `size` bytes of decrypted RomFS at `off` into dst */
int romfs_read(uint64_t off, uint8_t *dst, uint64_t size) {
    if (off >= g_data_size) return 0;
    if (size > g_data_size - off) size = g_data_size - off;
    if (!g_patched) return ctr_read(&g_base, g_data_off + off, dst, size, g_base.ctr_hi, 1);
    uint64_t virt = g_data_off + off;
    while (size) {
        uint32_t lo = 0, hi = g_nind;                  /* last entry with virt <= virt */
        while (hi - lo > 1) { uint32_t m = (lo + hi) / 2; if (g_ind[m].virt <= virt) lo = m; else hi = m; }
        uint64_t end = lo + 1 < g_nind ? g_ind[lo + 1].virt : ~0ULL;
        uint64_t take = size < end - virt ? size : end - virt;
        uint64_t phys = g_ind[lo].phys + (virt - g_ind[lo].virt);
        int ok = g_ind[lo].storage == 0 ? ctr_read(&g_base, g_base.sec_off + phys, dst, take, g_base.ctr_hi, 1)
                                        : patch_read(phys, dst, take);
        if (!ok) return 0;
        dst += take; virt += take; size -= take;
    }
    return 1;
}
