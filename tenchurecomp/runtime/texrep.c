/* PCSX2-compatible HD texture replacement loader and hasher. */
#define XXH_INLINE_ALL
#include "third_party/xxhash.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_FAILURE_STRINGS
#include "third_party/stb_image.h"

#include "texrep.h"
#include "rt.h"
#include "config.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

/* ---- block swizzle tables (must match gs_mem.c) ------------------------------ */
static const u8 tr_blk32[4][8] = {
    { 0,  1,  4,  5, 16, 17, 20, 21}, { 2,  3,  6,  7, 18, 19, 22, 23},
    { 8,  9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
static const u8 tr_blk16[8][4] = {
    { 0,  2,  8, 10}, { 1,  3,  9, 11}, { 4,  6, 12, 14}, { 5,  7, 13, 15},
    {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};

static inline u32 tr_bw1(u32 bw) { return bw ? bw : 1; }

/* ---- hash index table -------------------------------------------------------- */
typedef struct {
    u64 tex0_hash;
    u64 clut_hash;
    u32 bits;
    u8 is_dds;
    wchar_t *path;
} rep_entry;

static rep_entry *rep_list;
static size_t rep_count, rep_cap;
static u32 *rep_table;   /* 1-based index into rep_list; 0 = empty */
static size_t rep_mask;
static int rep_inited;
static u64 stat_hits, stat_loads, stat_bytes;

/* GPU LRU cache for decoded replacement textures: avoids re-reading PNG/DDS
 * from disk when the game streams different textures through the same TBP. */
#define NREP_GPU 256
typedef struct {
    u32 rep_id;   /* 1-based index into rep_list; 0 = empty */
    dtex tex;
    u64 stamp;
} rep_gpu_slot;
static rep_gpu_slot rep_gpu[NREP_GPU];
static u64 rep_gpu_clock;

static u64 mix_key(u64 t0, u64 ch, u32 bits) {
    u64 h = t0 ^ (ch * 0x9e3779b97f4a7c15ull) ^ ((u64)bits * 0xbf58476d1ce4e5b9ull);
    h ^= h >> 30; h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27; h *= 0x94d049bb133111ebull;
    return h ^ (h >> 31);
}

static int parse_hex64(const char *s, u64 *out, const char **end_out) {
    if (!isxdigit((unsigned char)*s)) return 0;
    u64 v = 0; int n = 0;
    while (isxdigit((unsigned char)*s)) {
        char c = *s++;
        u32 d = (c >= '0' && c <= '9') ? (u32)(c - '0') : (u32)(tolower((unsigned char)c) - 'a' + 10);
        if (n >= 16) return 0;
        v = (v << 4) | d;
        n++;
    }
    *out = v;
    *end_out = s;
    return 1;
}

static int parse_rep_filename(const char *name, u64 *t0_out, u64 *ch_out, u32 *bits_out, int *is_dds_out) {
    const char *p = name;
    u64 a = 0, b = 0, c = 0;
    if (!parse_hex64(p, &a, &p) || *p != '-') return 0;
    p++;
    if (!parse_hex64(p, &b, &p)) return 0;
    if (*p == '-') {
        p++;
        if (!parse_hex64(p, &c, &p)) return 0;
        if (c > 0xffffffffull) return 0;
        *t0_out = a;
        *ch_out = b;
        *bits_out = (u32)c & ~(1u << 14);
    } else {
        if (b > 0xffffffffull) return 0;
        *t0_out = a;
        *ch_out = 0;
        *bits_out = (u32)b & ~(1u << 14);
    }
    if (_stricmp(p, ".png") == 0) { *is_dds_out = 0; return 1; }
    if (_stricmp(p, ".dds") == 0) { *is_dds_out = 1; return 1; }
    return 0;
}

static void add_entry(u64 t0, u64 ch, u32 bits, int is_dds, const wchar_t *wpath) {
    if (rep_count == rep_cap) {
        size_t ncap = rep_cap ? rep_cap * 2 : 1024;
        rep_entry *nl = realloc(rep_list, ncap * sizeof *nl);
        if (!nl) return;
        rep_list = nl; rep_cap = ncap;
    }
    size_t len = wcslen(wpath) + 1;
    wchar_t *copy = malloc(len * sizeof(wchar_t));
    if (!copy) return;
    memcpy(copy, wpath, len * sizeof(wchar_t));
    rep_list[rep_count++] = (rep_entry){ t0, ch, bits, (u8)is_dds, copy };
}

static void scan_dir(const wchar_t *dir) {
    size_t dlen = wcslen(dir);
    wchar_t *pat = malloc((dlen + 8) * sizeof(wchar_t));
    if (!pat) return;
    swprintf(pat, dlen + 8, L"%ls\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    free(pat);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        size_t flen = wcslen(fd.cFileName);
        wchar_t *full = malloc((dlen + flen + 4) * sizeof(wchar_t));
        if (!full) continue;
        swprintf(full, dlen + flen + 4, L"%ls\\%ls", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            scan_dir(full);
        } else {
            char utf8[MAX_PATH * 4];
            if (WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, utf8, sizeof utf8, NULL, NULL) > 0) {
                u64 t0 = 0, ch = 0; u32 bits = 0; int is_dds = 0;
                if (parse_rep_filename(utf8, &t0, &ch, &bits, &is_dds))
                    add_entry(t0, ch, bits, is_dds, full);
            }
        }
        free(full);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static void build_table(void) {
    if (!rep_count) return;
    size_t sz = 1024;
    while (sz < rep_count * 2) sz <<= 1;
    rep_table = calloc(sz, sizeof *rep_table);
    if (!rep_table) return;
    rep_mask = sz - 1;
    for (size_t i = 0; i < rep_count; i++) {
        rep_entry *e = &rep_list[i];
        size_t slot = (size_t)mix_key(e->tex0_hash, e->clut_hash, e->bits) & rep_mask;
        while (rep_table[slot]) {
            rep_entry *cur = &rep_list[rep_table[slot] - 1];
            if (cur->tex0_hash == e->tex0_hash && cur->clut_hash == e->clut_hash && cur->bits == e->bits) {
                /* Prefer DDS over PNG if both exist for the same hash */
                if (e->is_dds && !cur->is_dds) rep_table[slot] = (u32)(i + 1);
                break;
            }
            slot = (slot + 1) & rep_mask;
        }
        if (!rep_table[slot]) rep_table[slot] = (u32)(i + 1);
    }
}

void texrep_init(void) {
    if (rep_inited) return;
    rep_inited = 1;
    const char *env_en = getenv("GS_TEX_REPLACE");
    if (env_en && atoi(env_en) == 0) { LOG("texrep: disabled by GS_TEX_REPLACE=0\n"); return; }
    if (!g_cfg.textures) { LOG("texrep: disabled in tenchu.ini\n"); return; }
    const char *dir = getenv("GS_TEX_DIR");
    if (!dir || !*dir) dir = g_cfg.textures_dir[0] ? g_cfg.textures_dir : "replacements";
    wchar_t wdir[MAX_PATH * 2];
    if (MultiByteToWideChar(CP_UTF8, 0, dir, -1, wdir, sizeof wdir / sizeof wdir[0]) <= 0) return;
    DWORD attr = GetFileAttributesW(wdir);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        if (g_cfg.textures_dir[0] || getenv("GS_TEX_DIR"))
            LOG("texrep: folder not found: %s\n", dir);
        return;
    }
    scan_dir(wdir);
    build_table();
    LOG("texrep: indexed %zu replacement textures from %s\n", rep_count, dir);
}

void texrep_shutdown(void) {
    if (rep_count)
        LOG("texrep: %llu hits, %llu disk loads (%.1f MB decoded)\n",
            (unsigned long long)stat_hits, (unsigned long long)stat_loads,
            (double)stat_bytes / (1024.0 * 1024.0));
    for (size_t i = 0; i < rep_count; i++) free(rep_list[i].path);
    free(rep_list); rep_list = NULL; rep_count = rep_cap = 0;
    free(rep_table); rep_table = NULL; rep_mask = 0;
    rep_inited = 0;
}

int texrep_active(void) {
    return g_cfg.textures && rep_table != NULL && rep_count > 0;
}

static u32 lookup_entry_id(u64 t0, u64 ch, u32 bits) {
    size_t slot = (size_t)mix_key(t0, ch, bits) & rep_mask;
    while (rep_table[slot]) {
        const rep_entry *e = &rep_list[rep_table[slot] - 1];
        if (e->tex0_hash == t0 && e->clut_hash == ch && e->bits == bits) return rep_table[slot];
        slot = (slot + 1) & rep_mask;
    }
    return 0;
}

/* ---- PCSX2 XXH3-64 texture hashing ------------------------------------------ */
static int is_pal_psm(u32 psm) {
    return psm == PSMT8 || psm == PSMT4 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH;
}

static inline u32 tr_exp16(u32 c, const gs_draw_state *s) {
    u32 r = (c & 31) << 3, g = ((c >> 5) & 31) << 3, b = ((c >> 10) & 31) << 3;
    u32 a = (c & 0x8000) ? s->ta1 : ((s->aem && !(c & 0x7fff)) ? 0 : s->ta0);
    return r | (g << 8) | (b << 16) | (a << 24);
}

static inline u32 tr_exp24(u32 c, const gs_draw_state *s) {
    c &= 0xffffff;
    return c | ((s->aem && !c) ? 0 : s->ta0 << 24);
}

static void hash_texture_level(const gs_draw_state *s, u32 bp, u32 bw, u32 tw_log, u32 th_log,
                               XXH3_state_t *hst, u8 **tmp, size_t *tmp_cap) {
    u32 w = 1u << tw_log, h = 1u << th_log, psm = s->tpsm;
    u32 bwx = tr_bw1(bw);

    /* Fast path: full-block VRAM hashing when block size divides texture and fmsk == 0xFFFFFFFF */
    if ((psm == PSMCT32 || psm == PSMZ32) && w >= 8 && h >= 8) {
        u32 bx_end = w >> 3, by_end = h >> 3, z = (psm == PSMZ32) ? 24u : 0u;
        for (u32 by = 0; by < by_end; by++) {
            for (u32 bx = 0; bx < bx_end; bx++) {
                u32 page = (by >> 2) * bwx + (bx >> 3);
                u32 blk = bp + page * 32 + (tr_blk32[by & 3][bx & 7] ^ z);
                XXH3_64bits_update(hst, gs_vram + ((size_t)(blk & 16383u) * 256u), 256);
            }
        }
        return;
    }
    if (psm == PSMT8 && w >= 16 && h >= 16) {
        u32 ppr = bwx >> 1; if (!ppr) ppr = 1;
        u32 bx_end = w >> 4, by_end = h >> 4;
        for (u32 by = 0; by < by_end; by++) {
            for (u32 bx = 0; bx < bx_end; bx++) {
                u32 page = (by >> 2) * ppr + (bx >> 3);
                u32 blk = bp + page * 32 + tr_blk32[by & 3][bx & 7];
                XXH3_64bits_update(hst, gs_vram + ((size_t)(blk & 16383u) * 256u), 256);
            }
        }
        return;
    }
    if (psm == PSMT4 && w >= 32 && h >= 16) {
        u32 ppr = bwx >> 1; if (!ppr) ppr = 1;
        u32 bx_end = w >> 5, by_end = h >> 4;
        for (u32 by = 0; by < by_end; by++) {
            for (u32 bx = 0; bx < bx_end; bx++) {
                u32 page = (by >> 3) * ppr + (bx >> 2);
                u32 blk = bp + page * 32 + tr_blk16[by & 7][bx & 3];
                XXH3_64bits_update(hst, gs_vram + ((size_t)(blk & 16383u) * 256u), 256);
            }
        }
        return;
    }

    /* Expanded path: formats with fmsk != 0xFFFFFFFF or smaller than one block */
    int pal = is_pal_psm(psm);
    size_t row_bytes = pal ? (size_t)w : (size_t)w * 4;
    size_t need = row_bytes * h + (size_t)w * 4;
    if (need > *tmp_cap) {
        u8 *nb = realloc(*tmp, need);
        if (!nb) return;
        *tmp = nb; *tmp_cap = need;
    }
    u8 *dst = *tmp;
    u32 *scratch = (u32 *)(dst + row_bytes * h);

    if (psm == PSMCT32 || psm == PSMZ32) {
        for (u32 y = 0; y < h; y++)
            gs_read_span32(psm, bp, bw, y, w, (u32 *)(dst + (size_t)y * row_bytes));
    } else if (psm == PSMCT24 || psm == PSMZ24) {
        for (u32 y = 0; y < h; y++) {
            u32 *row = (u32 *)(dst + (size_t)y * row_bytes);
            gs_read_span32(psm, bp, bw, y, w, row);
            for (u32 x = 0; x < w; x++) row[x] = tr_exp24(row[x], s);
        }
    } else if (pal) {
        for (u32 y = 0; y < h; y++) {
            gs_read_row(psm, bp, bw, 0, y, w, scratch);
            u8 *row = dst + (size_t)y * row_bytes;
            for (u32 x = 0; x < w; x++) row[x] = (u8)(scratch[x] & 255u);
        }
    } else {
        for (u32 y = 0; y < h; y++) {
            gs_read_row(psm, bp, bw, 0, y, w, scratch);
            u32 *row = (u32 *)(dst + (size_t)y * row_bytes);
            for (u32 x = 0; x < w; x++) row[x] = tr_exp16(scratch[x], s);
        }
    }
    XXH3_64bits_update(hst, dst, row_bytes * h);
}

/* ---- DDS decoder (DXT1, DXT3, DXT5, BGRA8/RGBA8) ----------------------------- */
static void dxt_rgb565(u16 c, u8 out[3]) {
    u32 r = (c >> 11) & 31u, g = (c >> 5) & 63u, b = c & 31u;
    out[0] = (u8)((r << 3) | (r >> 2));
    out[1] = (u8)((g << 2) | (g >> 4));
    out[2] = (u8)((b << 3) | (b >> 2));
}

static void dxt_color_block(const u8 *blk, u32 *rgba, int stride, int bw, int bh, int allow_alpha1) {
    u16 c0 = (u16)(blk[0] | (blk[1] << 8));
    u16 c1 = (u16)(blk[2] | (blk[3] << 8));
    u8 p[4][4];
    dxt_rgb565(c0, p[0]); p[0][3] = 255;
    dxt_rgb565(c1, p[1]); p[1][3] = 255;
    if (!allow_alpha1 || c0 > c1) {
        for (int i = 0; i < 3; i++) {
            p[2][i] = (u8)((2 * p[0][i] + p[1][i]) / 3);
            p[3][i] = (u8)((p[0][i] + 2 * p[1][i]) / 3);
        }
        p[2][3] = 255; p[3][3] = 255;
    } else {
        for (int i = 0; i < 3; i++) {
            p[2][i] = (u8)((p[0][i] + p[1][i]) / 2);
            p[3][i] = 0;
        }
        p[2][3] = 255; p[3][3] = 0;
    }
    u32 idx = (u32)blk[4] | ((u32)blk[5] << 8) | ((u32)blk[6] << 16) | ((u32)blk[7] << 24);
    for (int y = 0; y < bh; y++) {
        for (int x = 0; x < bw; x++) {
            u32 ci = (idx >> ((y * 4 + x) * 2)) & 3u;
            u32 px = (u32)p[ci][0] | ((u32)p[ci][1] << 8) | ((u32)p[ci][2] << 16) | ((u32)p[ci][3] << 24);
            rgba[y * stride + x] = px;
        }
    }
}

static u32 *load_dds(FILE *f, int *w_out, int *h_out) {
    u8 hdr[148];
    if (fread(hdr, 1, 128, f) != 128) return NULL;
    if (memcmp(hdr, "DDS ", 4) != 0) return NULL;
    u32 h = (u32)hdr[12] | ((u32)hdr[13] << 8) | ((u32)hdr[14] << 16) | ((u32)hdr[15] << 24);
    u32 w = (u32)hdr[16] | ((u32)hdr[17] << 8) | ((u32)hdr[18] << 16) | ((u32)hdr[19] << 24);
    if (!w || !h || w > 16384 || h > 16384) return NULL;
    u32 pf_flags = (u32)hdr[80] | ((u32)hdr[81] << 8) | ((u32)hdr[82] << 16) | ((u32)hdr[83] << 24);
    const char *fourcc = (const char *)(hdr + 84);
    int kind = 0;   /* 1=DXT1, 3=DXT3, 5=DXT5, 32=RGBA/BGRA */
    if (pf_flags & 0x4) {
        if (memcmp(fourcc, "DXT1", 4) == 0) kind = 1;
        else if (memcmp(fourcc, "DXT3", 4) == 0) kind = 3;
        else if (memcmp(fourcc, "DXT5", 4) == 0) kind = 5;
        else if (memcmp(fourcc, "DX10", 4) == 0) {
            if (fread(hdr + 128, 1, 20, f) != 20) return NULL;
            u32 dxgi = (u32)hdr[128] | ((u32)hdr[129] << 8) | ((u32)hdr[130] << 16) | ((u32)hdr[131] << 24);
            if (dxgi >= 70 && dxgi <= 72) kind = 1;
            else if (dxgi >= 73 && dxgi <= 75) kind = 3;
            else if (dxgi >= 76 && dxgi <= 78) kind = 5;
            else if (dxgi >= 27 && dxgi <= 32) kind = 32;
        }
    } else if (pf_flags & 0x40) {
        u32 bpp = (u32)hdr[88] | ((u32)hdr[89] << 8) | ((u32)hdr[90] << 16) | ((u32)hdr[91] << 24);
        if (bpp == 32) kind = 32;
    }
    if (!kind) return NULL;
    u32 *out = malloc((size_t)w * h * 4);
    if (!out) return NULL;

    if (kind == 32) {
        size_t nb = (size_t)w * h * 4;
        if (fread(out, 1, nb, f) != nb) { free(out); return NULL; }
        u32 rmask = (u32)hdr[92] | ((u32)hdr[93] << 8) | ((u32)hdr[94] << 16) | ((u32)hdr[95] << 24);
        if (rmask == 0x00ff0000u) {   /* BGRA -> RGBA */
            size_t np = (size_t)w * h;
            for (size_t i = 0; i < np; i++) {
                u32 v = out[i];
                out[i] = (v & 0xff00ff00u) | ((v >> 16) & 0xffu) | ((v & 0xffu) << 16);
            }
        }
        *w_out = (int)w; *h_out = (int)h;
        return out;
    }

    u32 bx_cnt = (w + 3) / 4, by_cnt = (h + 3) / 4;
    size_t blk_sz = (kind == 1) ? 8 : 16;
    size_t row_bytes = (size_t)bx_cnt * blk_sz;
    u8 *row = malloc(row_bytes);
    if (!row) { free(out); return NULL; }
    for (u32 by = 0; by < by_cnt; by++) {
        if (fread(row, 1, row_bytes, f) != row_bytes) { free(row); free(out); return NULL; }
        int bh = (int)((by * 4 + 4 <= h) ? 4 : (h - by * 4));
        for (u32 bx = 0; bx < bx_cnt; bx++) {
            int bw = (int)((bx * 4 + 4 <= w) ? 4 : (w - bx * 4));
            const u8 *b = row + (size_t)bx * blk_sz;
            u32 *dst = out + (size_t)(by * 4) * w + (bx * 4);
            if (kind == 1) {
                dxt_color_block(b, dst, (int)w, bw, bh, 1);
            } else if (kind == 3) {
                dxt_color_block(b + 8, dst, (int)w, bw, bh, 0);
                for (int y = 0; y < bh; y++) {
                    u16 ar = (u16)(b[y * 2] | (b[y * 2 + 1] << 8));
                    for (int x = 0; x < bw; x++) {
                        u32 a4 = (ar >> (x * 4)) & 15u;
                        u32 a8 = a4 | (a4 << 4);
                        dst[y * (int)w + x] = (dst[y * (int)w + x] & 0x00ffffffu) | (a8 << 24);
                    }
                }
            } else {   /* DXT5 */
                dxt_color_block(b + 8, dst, (int)w, bw, bh, 0);
                u8 a[8];
                a[0] = b[0]; a[1] = b[1];
                if (a[0] > a[1]) {
                    for (int i = 1; i <= 6; i++) a[i + 1] = (u8)(((7 - i) * a[0] + i * a[1]) / 7);
                } else {
                    for (int i = 1; i <= 4; i++) a[i + 1] = (u8)(((5 - i) * a[0] + i * a[1]) / 5);
                    a[6] = 0; a[7] = 255;
                }
                u64 bits = 0;
                for (int i = 0; i < 6; i++) bits |= (u64)b[2 + i] << (i * 8);
                for (int y = 0; y < bh; y++) {
                    for (int x = 0; x < bw; x++) {
                        u32 ai = (u32)((bits >> ((y * 4 + x) * 3)) & 7u);
                        dst[y * (int)w + x] = (dst[y * (int)w + x] & 0x00ffffffu) | ((u32)a[ai] << 24);
                    }
                }
            }
        }
    }
    free(row);
    *w_out = (int)w; *h_out = (int)h;
    return out;
}

static u32 *load_image_file(const rep_entry *e, int *w_out, int *h_out) {
    FILE *f = _wfopen(e->path, L"rb");
    if (!f) return NULL;
    u32 *pix = NULL;
    if (e->is_dds) {
        pix = load_dds(f, w_out, h_out);
    } else {
        int w = 0, h = 0, comp = 0;
        u8 *raw = stbi_load_from_file(f, &w, &h, &comp, 4);
        if (raw) {
            if (comp == 3) {
                /* PCSX2 fills missing alpha in RGB PNGs with 0x80 (GS full opacity) */
                size_t n = (size_t)w * h;
                u32 *p = (u32 *)raw;
                for (size_t i = 0; i < n; i++) p[i] = (p[i] & 0x00ffffffu) | 0x80000000u;
            }
            pix = (u32 *)raw;
            *w_out = w; *h_out = h;
        }
    }
    fclose(f);
    return pix;
}

u32 texrep_lookup(const gs_draw_state *s) {
    if (!texrep_active()) return 0;
    int pal = is_pal_psm(s->tpsm);
    u32 bits = (s->tpsm & 63u) | ((s->tw & 15u) << 6) | ((s->th & 15u) << 10);
    if (!pal && s->tpsm != PSMCT32 && s->tpsm != PSMZ32)
        bits |= ((s->ta0 & 255u) << 15) | ((s->aem & 1u) << 23) | ((s->ta1 & 255u) << 24);

    u64 ch = 0;
    if (pal) {
        u32 lut[256]; int n = 0;
        gs_read_clut(s, lut, &n);
        if (n > 0) ch = XXH3_64bits(lut, (size_t)n * sizeof(u32));
    }

    static u8 *tmp; static size_t tmp_cap;
    XXH3_state_t hst;
    XXH3_64bits_reset(&hst);
    hash_texture_level(s, s->tbp, s->tbw, s->tw, s->th, &hst, &tmp, &tmp_cap);
    u64 t0 = XXH3_64bits_digest(&hst);

    u32 id = lookup_entry_id(t0, ch, bits);
    if (!id && pal && ch) id = lookup_entry_id(t0, 0, bits);
    if (!id && s->mxl > 0) {
        /* Try hashing base + mip levels (PCSX2 mipmap hash) */
        for (u32 k = 1; k <= s->mxl && k <= 6; k++) {
            u32 mtw = s->tw > k ? s->tw - k : 0;
            u32 mth = s->th > k ? s->th - k : 0;
            hash_texture_level(s, s->miptbp[k - 1], s->miptbw[k - 1], mtw, mth, &hst, &tmp, &tmp_cap);
        }
        u64 t0_mip = XXH3_64bits_digest(&hst);
        id = lookup_entry_id(t0_mip, ch, bits);
        if (!id && pal && ch) id = lookup_entry_id(t0_mip, 0, bits);
    }
    if (!id) {
        static int log_on = -1, nlog;
        if (log_on < 0) log_on = getenv("GS_TEX_LOG") != NULL;
        if (log_on && nlog < 40) {
            nlog++;
            LOG("texrep miss: %llx-%llx-%08x (psm=%x tw=%u th=%u cpsm=%x csa=%u mxl=%u)\n",
                (unsigned long long)t0, (unsigned long long)ch, bits,
                s->tpsm, s->tw, s->th, s->cpsm, s->csa, s->mxl);
        }
    }
    return id;
}

dtex texrep_acquire(u32 rep_id) {
    if (!rep_id || rep_id > rep_count) return 0;
    stat_hits++;
    rep_gpu_slot *old = &rep_gpu[0];
    for (int i = 0; i < NREP_GPU; i++) {
        if (rep_gpu[i].rep_id == rep_id) {
            rep_gpu[i].stamp = ++rep_gpu_clock;
            return rep_gpu[i].tex;
        }
        if (!rep_gpu[i].rep_id) { old = &rep_gpu[i]; break; }
        if (rep_gpu[i].stamp < old->stamp) old = &rep_gpu[i];
    }
    int w = 0, h = 0;
    u32 *pix = load_image_file(&rep_list[rep_id - 1], &w, &h);
    if (!pix) return 0;
    dtex t = dev_tex_new(w, h, DF_RGBA8);
    if (!t) { free(pix); return 0; }
    dev_tex_upload(t, 0, 0, w, h, pix);
    free(pix);
    if (old->rep_id && old->tex) dev_tex_free(old->tex);
    old->rep_id = rep_id;
    old->tex = t;
    old->stamp = ++rep_gpu_clock;
    stat_loads++;
    stat_bytes += (u64)w * h * 4;
    return t;
}
