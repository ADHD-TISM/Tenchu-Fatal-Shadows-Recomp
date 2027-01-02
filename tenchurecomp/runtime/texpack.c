/* HD textures. textures\dump\<hash>.png: every different texture the game draws, written once
 * (tenchu.ini texture_dump = 1). textures\pack\<hash>.png: a replacement, 2, 4 or 8 times the size, drawn
 * in the original's place (texture_pack = 1, the default; without the folder nothing changes). The hash
 * is of the decoded pixels and the size, so another palette is another picture.
 *
 * A PNG's alpha is the texture's alpha as the game stores it, with no conversion (most textures are
 * 255 throughout; on the GS 128 already means opaque in blending).
 *
 * PNG files are read on a worker thread (Windows Imaging Component), mip levels made there; the
 * graphics thread uploads. The original is drawn until then. */
#include "rt.h"
#include "config.h"
#include "texpack.h"
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define DUMP_DIR "textures\\dump"
#define PACK_DIR "textures\\pack"
#define MAX_PACK 65536
#define MAX_LOADED 1500         /* one image each; gs_vk.c has 4096 for everything */
#define MAX_WAITING (256u << 20)     /* bytes of pictures read but not yet uploaded: the worker waits (Codex) */
#define UPLOAD_PER_FRAME (2u << 20)   /* bytes a frame: a large picture goes up in bands over several frames (Codex) */
#define HOLD_READY 120                /* presents a read picture may wait for room: its pixels hold up the reader (Codex) */
#define RETRY_NO_ROOM 300             /* presents before a picture that did not fit is read again */
#define RETRY_FAILED 600              /* the same after the graphics device refused it (perhaps only for now) */

enum { P_IDLE, P_QUEUED, P_READY, P_UPLOAD, P_LOADED, P_BAD };   /* P_UPLOAD: admitted, its image filling over frames */
typedef struct {
    u64 hash;
    volatile LONG state;
    int w, h, levels;           /* of the replacement */
    u32 *pix[7];                /* P_READY: the levels, waiting for upload */
    int up_level, up_row;       /* P_UPLOAD: how far the upload has got */
    size_t need;                /* graphics memory its image takes: the device's size if it says, else the pixels' */
    LONG turn; u64 since;       /* P_READY: the order it was read in; the present it was first seen read */
    u32 orig_w, orig_h;         /* the texture that asked */
    texrep rep;
    u64 used;                   /* present number of the last draw */
    u64 retry;                  /* a failed upload: not asked for again before this present */
    size_t bytes;
} item;

static item *items; static int n_items;
static int want_dump, inited, n_loaded;
static size_t loaded_bytes;
static u64 frame_no;
static volatile LONG64 waiting_bytes;
static size_t uploaded_this_frame, peak_bytes; static unsigned n_uploads, n_evicts, n_refused;
static item *up_q[MAX_LOADED]; static int n_up;   /* P_UPLOAD in admission order: filled a little each frame (Codex) */
static SRWLOCK q_lock = SRWLOCK_INIT; static CONDITION_VARIABLE q_cv = CONDITION_VARIABLE_INIT;
static item *queue[512]; static int q_head, q_tail;

/* ---- PNG through WIC ----------------------------------------------------------------- */
static IWICImagingFactory *factory(void) {
    static __thread IWICImagingFactory *f; static __thread int tried;
    if (!tried) {
        tried = 1;
        CoInitializeEx(NULL, COINIT_MULTITHREADED);   /* a thread that already chose apartment keeps it */
        if (FAILED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&f))) {
            f = NULL; LOG("textures: no Windows imaging component: PNG files cannot be read or written\n");
        }
    }
    return f;
}
static void swap_rb(u32 *p, size_t n) { for (size_t i = 0; i < n; i++) { u32 v = p[i]; p[i] = (v & 0xff00ff00u) | (v >> 16 & 0xff) | (v & 0xff) << 16; } }

/* the size is checked before the pixels are decoded: a picture that cannot fit is never read (Codex) */
static int pack_scale(UINT W, UINT H, u32 ow, u32 oh) {
    for (u32 K = 2; K <= 8; K *= 2) if (ow && W == ow * K && H == oh * K) return (int)K;
    return 0;
}
static u32 *png_read(const char *path, int *w, int *h, u32 ow, u32 oh) {
    IWICImagingFactory *f = factory(); if (!f) return NULL;
    wchar_t wpath[MAX_PATH]; if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, MAX_PATH)) return NULL;
    IWICBitmapDecoder *dec = NULL; IWICBitmapFrameDecode *fr = NULL; IWICFormatConverter *cv = NULL; u32 *pix = NULL;
    UINT W = 0, H = 0;
    if (SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(f, wpath, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0, &fr)) && SUCCEEDED(IWICImagingFactory_CreateFormatConverter(f, &cv)) &&
        SUCCEEDED(IWICFormatConverter_Initialize(cv, (IWICBitmapSource *)fr, &GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(IWICFormatConverter_GetSize(cv, &W, &H)) && W && H && W <= 4096 && H <= 4096 && (!ow || pack_scale(W, H, ow, oh))) {
        pix = malloc((size_t)W * H * 4);
        if (pix && FAILED(IWICFormatConverter_CopyPixels(cv, NULL, W * 4, W * H * 4, (BYTE *)pix))) { free(pix); pix = NULL; }
    }
    if (cv) IWICFormatConverter_Release(cv);
    if (fr) IWICBitmapFrameDecode_Release(fr);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (pix) { swap_rb(pix, (size_t)W * H); *w = (int)W; *h = (int)H; }
    return pix;
}

/* rgba is changed (to the file's byte order); written aside, then renamed: never a half file under the name */
static int png_write(const char *path, u32 *rgba, u32 w, u32 h) {
    IWICImagingFactory *f = factory(); if (!f) return 0;
    char tmp[MAX_PATH + 8]; snprintf(tmp, sizeof tmp, "%s.new", path);
    wchar_t wtmp[MAX_PATH + 8]; if (!MultiByteToWideChar(CP_UTF8, 0, tmp, -1, wtmp, MAX_PATH + 8)) return 0;
    IWICStream *st = NULL; IWICBitmapEncoder *enc = NULL; IWICBitmapFrameEncode *fr = NULL; int ok = 0;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    swap_rb(rgba, (size_t)w * h);
    if (SUCCEEDED(IWICImagingFactory_CreateStream(f, &st)) && SUCCEEDED(IWICStream_InitializeFromFilename(st, wtmp, GENERIC_WRITE)) &&
        SUCCEEDED(IWICImagingFactory_CreateEncoder(f, &GUID_ContainerFormatPng, NULL, &enc)) &&
        SUCCEEDED(IWICBitmapEncoder_Initialize(enc, (IStream *)st, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(enc, &fr, NULL)) && SUCCEEDED(IWICBitmapFrameEncode_Initialize(fr, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetSize(fr, w, h)) && SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(fr, &fmt)) &&
        IsEqualGUID(&fmt, &GUID_WICPixelFormat32bppBGRA) &&
        SUCCEEDED(IWICBitmapFrameEncode_WritePixels(fr, h, w * 4, w * h * 4, (BYTE *)rgba)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Commit(fr)) && SUCCEEDED(IWICBitmapEncoder_Commit(enc))) ok = 1;
    if (fr) IWICBitmapFrameEncode_Release(fr);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (st) IWICStream_Release(st);
    if (ok) ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) DeleteFileA(tmp);
    return ok;
}

/* ---- the worker ----------------------------------------------------------------------- */
/* half size: each pixel the mean of 4, colours weighted by alpha so clear pixels do not darken edges */
static u32 *half(const u32 *s, int w, int h) {
    int hw = w / 2, hh = h / 2;
    u32 *d = malloc((size_t)hw * hh * 4);
    if (!d) return NULL;
    for (int y = 0; y < hh; y++) for (int x = 0; x < hw; x++) {
        u32 p[4] = { s[2 * y * w + 2 * x], s[2 * y * w + 2 * x + 1], s[(2 * y + 1) * w + 2 * x], s[(2 * y + 1) * w + 2 * x + 1] };
        u32 a = 0, c[3] = { 0, 0, 0 };
        for (int k = 0; k < 4; k++) { u32 pa = p[k] >> 24; a += pa; for (int j = 0; j < 3; j++) c[j] += (p[k] >> 8 * j & 0xff) * (pa + 1); }
        u32 v = ((a + 2) / 4) << 24;
        for (int j = 0; j < 3; j++) v |= (c[j] / (a + 4)) << 8 * j;
        d[y * hw + x] = v;
    }
    return d;
}

static void load_item(item *it) {
    char path[MAX_PATH]; snprintf(path, sizeof path, PACK_DIR "\\%016llx.png", (unsigned long long)it->hash);
    int w = 0, h = 0; u32 *pix = png_read(path, &w, &h, it->orig_w, it->orig_h);
    if (!pix) {
        LOG("textures: cannot use %s: unreadable, or not 2, 4 or 8 times %ux%u (4096 at most)\n", path, it->orig_w, it->orig_h);
        InterlockedExchange(&it->state, P_BAD); return;
    }
    int K = w / (int)it->orig_w;
    it->w = w; it->h = h; it->rep.K = K;
    it->pix[0] = pix; it->levels = 1; it->bytes = (size_t)w * h * 4;
    for (int lw = w, lh = h; it->levels < 7 && lw >= 8 && lh >= 8; lw /= 2, lh /= 2) {
        u32 *d = half(it->pix[it->levels - 1], lw, lh);
        if (!d) break;
        it->pix[it->levels++] = d; it->bytes += (size_t)(lw / 2) * (lh / 2) * 4;
    }
    static LONG turn;   /* one reader thread */
    it->turn = turn++; it->since = 0; it->need = 0;
    InterlockedExchangeAdd64(&waiting_bytes, (LONG64)it->bytes);
    InterlockedExchange(&it->state, P_READY);
}

static DWORD WINAPI worker(void *arg) {
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        AcquireSRWLockExclusive(&q_lock);
        while (q_head == q_tail) SleepConditionVariableSRW(&q_cv, &q_lock, INFINITE, 0);
        item *it = queue[q_tail++ & 511];
        ReleaseSRWLockExclusive(&q_lock);
        while (waiting_bytes > (LONG64)MAX_WAITING) Sleep(10);   /* texpack_frame drops what nothing draws */
        load_item(it);
    }
    return 0;
}

/* ---- the graphics thread -------------------------------------------------------------- */
static int by_hash(const void *a, const void *b) { u64 x = ((const item *)a)->hash, y = ((const item *)b)->hash; return x < y ? -1 : x > y; }

static void scan(void) {
    WIN32_FIND_DATAA fd;
    HANDLE f = FindFirstFileA(PACK_DIR "\\*.png", &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    items = calloc(MAX_PACK, sizeof *items);
    if (!items) { FindClose(f); return; }
    do {
        char *end; u64 hash = strtoull(fd.cFileName, &end, 16);
        if (end - fd.cFileName != 16 || n_items >= MAX_PACK) continue;
        if (_stricmp(end, ".png")) continue;
        items[n_items++].hash = hash;
    } while (FindNextFileA(f, &fd));
    FindClose(f);
    qsort(items, (size_t)n_items, sizeof *items, by_hash);
}

static void stats(void) { LOG("textures: %u pictures loaded, %u dropped for the memory limit, %u too large for it, %.0f MB at most\n", n_uploads, n_evicts, n_refused, peak_bytes / 1048576.0); }

static void init(void) {
    inited = 1;
    want_dump = g_cfg.texture_dump;
    if (want_dump) { CreateDirectoryA("textures", NULL); CreateDirectoryA(DUMP_DIR, NULL); LOG("textures: dumping to %s\n", DUMP_DIR); }
    scan();   /* also when switched off: the in-game menu can switch it on */
    if (n_items) {
        HANDLE t = CreateThread(NULL, 0, worker, NULL, 0, NULL);
        if (t) { CloseHandle(t); atexit(stats); LOG("textures: %d pictures in %s\n", n_items, PACK_DIR); }
        else n_items = 0;
    }
}

int texpack_count(void) { return n_items; }
int texpack_wanted(void) { return n_items && g_cfg.texture_pack; }
int texpack_active(void) { if (!inited) init(); return want_dump || n_items; }

u64 texpack_hash(const u32 *pix, u32 w, u32 h) {
    u64 x = 0xcbf29ce484222325ull ^ ((u64)w << 32 | h);
    for (size_t i = 0; i < (size_t)w * h; i++) { x ^= pix[i]; x *= 0x100000001b3ull; x ^= x >> 29; }
    return x ? x : 1;
}

void texpack_dump(u64 hash, const u32 *pix, u32 w, u32 h) {
    static u64 *seen; static u32 n;
    if (!want_dump) return;
    if (!seen) seen = calloc(1 << 16, sizeof *seen);
    if (!seen || n >= 48000) return;
    u32 k = (u32)(hash >> 24) & 0xffff;
    while (seen[k]) { if (seen[k] == hash) return; k = (k + 1) & 0xffff; }
    seen[k] = hash; n++;
    char path[MAX_PATH]; snprintf(path, sizeof path, DUMP_DIR "\\%016llx.png", (unsigned long long)hash);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return;   /* from an earlier run */
    u32 *out = malloc((size_t)w * h * 4);
    if (!out) return;
    memcpy(out, pix, (size_t)w * h * 4);   /* png_write reorders its argument */
    if (!png_write(path, out, w, h)) { static int told; if (told++ < 3) LOG("textures: cannot write %s\n", path); }
    free(out);
}

static size_t in_use(void) { return loaded_bytes + dev_tex_retiring(); }   /* a freed image counts until the device has let it go (Codex) */
static void release_tex(item *it) {
    if (!it->rep.tex) return;
    dev_tex_free(it->rep.tex); it->rep.tex = 0;
    n_loaded--; loaded_bytes -= it->need;
}
static void unload(item *it) {
    release_tex(it);
    InterlockedExchange(&it->state, P_IDLE);
}
static void drop_pixels(item *it) { for (int i = 0; i < 7; i++) { free(it->pix[i]); it->pix[i] = NULL; } }
/* a read picture that is not drawn (now): the original is drawn, and it is read again after delay presents */
static void drop_ready(item *it, u64 delay) {
    release_tex(it); drop_pixels(it);
    InterlockedExchangeAdd64(&waiting_bytes, -(LONG64)it->bytes);
    it->retry = frame_no + delay;
    InterlockedExchange(&it->state, P_IDLE);
}
static item *oldest_unused(void) {   /* loaded, not drawn in the last 2 presents */
    item *old = NULL;
    for (int i = 0; i < n_items; i++) if (items[i].state == P_LOADED && (!old || items[i].used < old->used)) old = &items[i];
    return old && old->used + 2 <= frame_no ? old : NULL;
}

/* Room for need bytes under texture_memory, past the ahead bytes that pictures read earlier wait for. 1: now.
   0: later, once the images being freed are gone (only the shortfall is freed, Codex). -1: nothing more can be freed. */
static int make_room(size_t need, size_t ahead) {
    size_t limit = (size_t)g_cfg.texture_memory << 20;
    if (ahead + need > limit) return 0;   /* the ones ahead go first: freeing would not help this one yet (Codex) */
    if (n_loaded >= MAX_LOADED) { item *old = oldest_unused(); if (!old) return -1; unload(old); n_evicts++; }
    while (loaded_bytes + ahead + need > limit) {
        item *old = oldest_unused();
        if (!old) return ahead || dev_tex_retiring() ? 0 : -1;
        unload(old); n_evicts++;
    }
    return in_use() + ahead + need <= limit;
}

/* a read picture that is drawn: give it an image and queue its upload; the original is drawn until it is up.
   0: it waits for room, which the ones after it must leave alone */
static int admit(item *it, size_t ahead) {
    size_t limit = (size_t)g_cfg.texture_memory << 20;
    if (!it->need) { it->need = dev_tex_need(it->w, it->h, it->levels); if (it->need < it->bytes) it->need = it->bytes; }
    if (it->need > limit) {   /* never fits: not read again */
        if (n_refused++ < 5) LOG("textures: %016llx needs %.0f MB, more than texture_memory\n", (unsigned long long)it->hash, it->need / 1048576.0);
        drop_ready(it, 0); InterlockedExchange(&it->state, P_BAD); return 1;
    }
    int room = make_room(it->need, ahead);
    if (room < 0) { drop_ready(it, RETRY_NO_ROOM); return 1; }   /* frees the reader too (Codex) */
    if (room == 0 || n_up >= MAX_LOADED) return 0;
    it->rep.tex = dev_tex_new_mips(it->w, it->h, it->levels);
    if (!it->rep.tex) { drop_ready(it, RETRY_FAILED); return 1; }
    n_loaded++; loaded_bytes += it->need;
    if (in_use() > peak_bytes) peak_bytes = in_use();
    it->up_level = it->up_row = 0;
    up_q[n_up++] = it;
    InterlockedExchange(&it->state, P_UPLOAD);
    return 1;
}
static int by_turn(const void *a, const void *b) { LONG d = (*(item *const *)a)->turn - (*(item *const *)b)->turn; return d < 0 ? -1 : d > 0; }
/* Once a present, the read pictures in the order they were read, so small ones drawn early in the frame cannot keep
   taking the room a large one waits for (Codex). One not drawn for a second, or waiting too long, gives its memory back. */
static void admit_ready(void) {
    static item *rq[MAX_PACK]; int n = 0;
    for (int i = 0; i < n_items && waiting_bytes; i++) {
        item *it = &items[i];
        if (it->state != P_READY) continue;
        if (!it->since) it->since = frame_no;
        if (it->used + 60 < frame_no) drop_ready(it, 0);
        else if (it->since + HOLD_READY < frame_no) drop_ready(it, RETRY_NO_ROOM);
        else if (it->used + 2 >= frame_no) rq[n++] = it;
    }
    qsort(rq, (size_t)n, sizeof *rq, by_turn);
    size_t ahead = 0;
    for (int i = 0; i < n; i++) if (!admit(rq[i], ahead)) ahead += rq[i]->need;
}

/* the next bands of the levels within this frame's upload allowance: 1 when all are up, 0 for later, -1 refused */
static int upload_some(item *it) {
    while (it->up_level < it->levels) {
        if (uploaded_this_frame >= UPLOAD_PER_FRAME) return 0;
        int lw = it->w >> it->up_level, lh = it->h >> it->up_level;
        int rows = (int)((UPLOAD_PER_FRAME - uploaded_this_frame) / ((size_t)lw * 4));
        if (rows < 1) rows = 1;
        if (rows > lh - it->up_row) rows = lh - it->up_row;
        if (!dev_tex_upload_level(it->rep.tex, it->up_level, lw, it->up_row, rows, it->pix[it->up_level] + (size_t)it->up_row * lw)) return -1;
        uploaded_this_frame += (size_t)lw * rows * 4;
        if ((it->up_row += rows) == lh) { it->up_level++; it->up_row = 0; }
    }
    return 1;
}

/* Admitted uploads go on in order whether or not their texture is on screen, so a picture seen in short bursts
   (camera cuts) still finishes (Codex). One is published with its last band: the draws come after it in the queue. */
static void run_uploads(void) {
    int k = 0;
    for (int i = 0; i < n_up; i++) {
        item *it = up_q[i];
        int r = upload_some(it);
        if (r < 0) { drop_ready(it, RETRY_FAILED); continue; }
        if (r > 0) {
            drop_pixels(it);
            InterlockedExchangeAdd64(&waiting_bytes, -(LONG64)it->bytes);
            it->rep.levels = it->levels; n_uploads++;
            InterlockedExchange(&it->state, P_LOADED);
            continue;
        }
        up_q[k++] = it;
    }
    n_up = k;
}

const texrep *texpack_get(u64 hash, u32 w, u32 h) {
    if (!texpack_wanted()) return NULL;
    item key; key.hash = hash;
    item *it = bsearch(&key, items, (size_t)n_items, sizeof *items, by_hash);
    if (!it) return NULL;
    it->used = frame_no;
    LONG s = it->state;
    if (s == P_LOADED) return it->orig_w == w && it->orig_h == h ? &it->rep : NULL;
    if (s == P_IDLE && frame_no >= it->retry) {
        it->orig_w = w; it->orig_h = h;
        AcquireSRWLockExclusive(&q_lock);
        if (q_head - q_tail < 512) { it->state = P_QUEUED; queue[q_head++ & 511] = it; WakeConditionVariable(&q_cv); }
        ReleaseSRWLockExclusive(&q_lock);
    }
    return NULL;   /* P_READY: admit_ready, at the next present */
}

/* HD textures switched off: give up the pictures on their way. The loaded ones stay, for switching back on */
static void drop_pending(void) {
    AcquireSRWLockExclusive(&q_lock);
    while (q_tail != q_head) queue[q_tail++ & 511]->state = P_IDLE;
    ReleaseSRWLockExclusive(&q_lock);
    while (n_up) drop_ready(up_q[--n_up], 0);
    for (int i = 0; i < n_items && waiting_bytes; i++) if (items[i].state == P_READY) drop_ready(&items[i], 0);
}

void texpack_frame(void) {
    frame_no++;
    uploaded_this_frame = 0;
    if (g_cfg.texture_pack) { run_uploads(); admit_ready(); }
    else drop_pending();
    size_t limit = (size_t)g_cfg.texture_memory << 20;
    while (n_loaded && loaded_bytes > limit) {
        item *old = oldest_unused();
        if (!old) break;   /* all in use: stay over */
        unload(old); n_evicts++;
    }
}
