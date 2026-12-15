/* The screenshot key (F12): the picture as the window shows it at output resolution, HUD included, without our
 * pause menu (gs_gl.c takes no press while it shows), saved as screenshots\tenchu-<date>-<time>-<ms>-<n>.png in the
 * game folder. The presenting code (gs_gl.c, gs_vk.c) reads the pixels; the PNG is written on its own thread, so
 * the game does not wait for it. From the WRC runtime (d7a2942, its F9 key). */
#include "rt.h"
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <stdlib.h>
#include <stdio.h>

volatile LONG g_shot_request;

typedef struct { u32 *pix; int w, h, bgra, flip; } shot;
static volatile LONG writing;   /* pictures being written: the exit waits for them */
static void wait_for_writers(void) { for (int i = 0; writing && i < 500; i++) Sleep(10); }

static int write_png(const char *path, const BYTE *bgra, UINT w, UINT h) {
    wchar_t wpath[MAX_PATH]; if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, MAX_PATH)) return 0;
    IWICImagingFactory *f = NULL; IWICStream *st = NULL; IWICBitmapEncoder *enc = NULL; IWICBitmapFrameEncode *fr = NULL; int ok = 0;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&f)) &&
        SUCCEEDED(IWICImagingFactory_CreateStream(f, &st)) && SUCCEEDED(IWICStream_InitializeFromFilename(st, wpath, GENERIC_WRITE)) &&
        SUCCEEDED(IWICImagingFactory_CreateEncoder(f, &GUID_ContainerFormatPng, NULL, &enc)) &&
        SUCCEEDED(IWICBitmapEncoder_Initialize(enc, (IStream *)st, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(enc, &fr, NULL)) && SUCCEEDED(IWICBitmapFrameEncode_Initialize(fr, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetSize(fr, w, h)) && SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(fr, &fmt)) &&
        IsEqualGUID(&fmt, &GUID_WICPixelFormat32bppBGRA) &&
        SUCCEEDED(IWICBitmapFrameEncode_WritePixels(fr, h, w * 4, w * h * 4, (BYTE *)bgra)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Commit(fr)) && SUCCEEDED(IWICBitmapEncoder_Commit(enc))) ok = 1;
    if (fr) IWICBitmapFrameEncode_Release(fr);
    if (enc) IWICBitmapEncoder_Release(enc);
    if (st) IWICStream_Release(st);
    if (f) IWICImagingFactory_Release(f);
    return ok;
}

static DWORD WINAPI shot_thread(void *arg) {
    shot *s = arg;
    size_t n = (size_t)s->w * s->h;
    u32 *out = malloc(n * 4);
    if (out && SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED))) {
        for (int y = 0; y < s->h; y++) {
            const u32 *in = s->pix + (size_t)(s->flip ? s->h - 1 - y : y) * s->w;
            u32 *o = out + (size_t)y * s->w;
            for (int x = 0; x < s->w; x++) {
                u32 c = in[x];
                if (!s->bgra) c = (c & 0x0000ff00u) | ((c & 0xff) << 16) | ((c >> 16) & 0xff);
                o[x] = c | 0xff000000u;   /* the window is opaque */
            }
        }
        CreateDirectoryA("screenshots", NULL);
        SYSTEMTIME t; GetLocalTime(&t);
        char path[MAX_PATH];   /* milliseconds: two presses in one second get two files */
        static volatile LONG seq;   /* two writers in one clock tick must not share a name */
        snprintf(path, sizeof path, "screenshots\\tenchu-%04u%02u%02u-%02u%02u%02u-%03u-%ld.png", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                 InterlockedIncrement(&seq));
        if (write_png(path, (const BYTE *)out, (UINT)s->w, (UINT)s->h)) LOG("screenshot: %s (%dx%d)\n", path, s->w, s->h);
        else LOG("screenshot: could not write %s\n", path);
        CoUninitialize();
    }
    free(out); free(s->pix); free(s);
    InterlockedDecrement(&writing);
    return 0;
}

/* pix: w x h, from malloc, taken over here; bgra: the bytes are B G R A; flip: the first row is the bottom one */
void screenshot_save(u32 *pix, int w, int h, int bgra, int flip) {
    shot *s = pix ? malloc(sizeof *s) : NULL;
    if (!s) { free(pix); return; }
    *s = (shot){ pix, w, h, bgra, flip };
    static int hooked; if (!hooked) { hooked = 1; atexit(wait_for_writers); }
    InterlockedIncrement(&writing);
    HANDLE th = CreateThread(NULL, 0, shot_thread, s, 0, NULL);
    if (th) CloseHandle(th); else { InterlockedDecrement(&writing); free(pix); free(s); }
}
