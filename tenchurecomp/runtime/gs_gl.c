/* GS back end on the GPU (OpenGL 3.3 core via WGL).
 *
 * - Each GS frame buffer the game draws to is a render target: an RGBA8
 *   texture + FBO of (FBW*64) x 1024 GS pixels at the internal scale. Z buffers
 *   are DEPTH32F textures keyed on ZBP; Z is written from the shader.
 * - Draws arrive as batches with one gs_draw_state; the fragment shader does
 *   texturing (texelFetch, GS wrap modes, bilinear by hand), TFX, fog, alpha
 *   test (two passes when AFAIL keeps something) and builds the GS blend
 *   (A-B)*C+D with dual-source blending.
 * - Local memory (gs_vram) stays the truth for everything not drawn on the
 *   GPU. Host uploads are mirrored into overlapping targets of the same
 *   layout; anything that reads memory a dirty target covers (texture decode,
 *   CLUT load, transfers) first downloads that target. Textures that are a
 *   target are sampled straight from it (copied first if it is also the one
 *   being drawn to).
 * - Decoded textures are cached on TEX0/CLUT/TEXA and a per-page write
 *   generation. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <GL/gl.h>
#include <stdlib.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <io.h>
#include "rt.h"
#include "gs.h"
#include "config.h"
#include "texpack.h"
#include "gs_fsr_gl.h"   /* FSR 1's two shaders (AMD, MIT), made by tools/shaders.py */
#include "gsdev.h"
#include <x86intrin.h>
#include <math.h>

#ifndef APIENTRY
#define APIENTRY
#endif
typedef char GLchar;
typedef ptrdiff_t GLsizeiptr;
#define GL_RGBA32F 0x8814
#define GL_TEXTURE0 0x84C0
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_FRAMEBUFFER 0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_RGBA8 0x8058
#define GL_DEPTH_COMPONENT32F 0x8CAC
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_FUNC_ADD 0x8006
#define GL_FUNC_SUBTRACT 0x800A
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_SRC1_COLOR 0x88F9
#define GL_ARRAY_BUFFER 0x8892
#define GL_PIXEL_PACK_BUFFER 0x88EB
#define GL_STREAM_READ 0x88E1
#define GL_READ_ONLY 0x88B8
#define GL_STREAM_DRAW 0x88E0
#define GL_DEPTH_COMPONENT 0x1902

#define GLF(X) \
    X(GLuint, glCreateShader, (GLenum)) \
    X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) \
    X(void, glCompileShader, (GLuint)) \
    X(void, glGetShaderiv, (GLuint, GLenum, GLint *)) \
    X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
    X(GLuint, glCreateProgram, (void)) \
    X(void, glAttachShader, (GLuint, GLuint)) \
    X(void, glLinkProgram, (GLuint)) \
    X(void, glGetProgramiv, (GLuint, GLenum, GLint *)) \
    X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
    X(void, glUseProgram, (GLuint)) \
    X(GLint, glGetUniformLocation, (GLuint, const GLchar *)) \
    X(void, glUniform1i, (GLint, GLint)) \
    X(void, glUniform1f, (GLint, GLfloat)) \
    X(void, glUniform2f, (GLint, GLfloat, GLfloat)) \
    X(void, glUniform3f, (GLint, GLfloat, GLfloat, GLfloat)) \
    X(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) \
    X(void, glUniform2i, (GLint, GLint, GLint)) \
    X(void, glUniform4i, (GLint, GLint, GLint, GLint, GLint)) \
    X(void, glUniform4ui, (GLint, GLuint, GLuint, GLuint, GLuint)) \
    X(void, glGenVertexArrays, (GLsizei, GLuint *)) \
    X(void, glBindVertexArray, (GLuint)) \
    X(void, glGenBuffers, (GLsizei, GLuint *)) \
    X(void, glBindBuffer, (GLenum, GLuint)) \
    X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum)) \
    X(void *, glMapBuffer, (GLenum, GLenum)) \
    X(GLboolean, glUnmapBuffer, (GLenum)) \
    X(void, glDeleteBuffers, (GLsizei, const GLuint *)) \
    X(void, glBufferSubData, (GLenum, ptrdiff_t, GLsizeiptr, const void *)) \
    X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
    X(void, glEnableVertexAttribArray, (GLuint)) \
    X(void, glGenFramebuffers, (GLsizei, GLuint *)) \
    X(void, glDeleteFramebuffers, (GLsizei, const GLuint *)) \
    X(void, glBindFramebuffer, (GLenum, GLuint)) \
    X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint)) \
    X(GLenum, glCheckFramebufferStatus, (GLenum)) \
    X(void, glDeleteProgram, (GLuint)) \
    X(void, glBlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum)) \
    X(void, glBlendEquationSeparate, (GLenum, GLenum)) \
    X(void, glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum)) \
    X(void, glActiveTexture, (GLenum)) \
    X(void, glGenQueries, (GLsizei, GLuint *)) \
    X(void, glBeginQuery, (GLenum, GLuint)) \
    X(void, glEndQuery, (GLenum)) \
    X(void, glGetQueryObjectui64v, (GLuint, GLenum, unsigned long long *))
#define X(r, n, a) static r (APIENTRY *n) a;
GLF(X)
#undef X

/* ---- GL state cache ---------------------------------------------------------
 * Each batch set ~15 pieces of state (~1000 batches a stage frame), most the
 * same as the batch before; the AMD driver was a fifth of the GS stage. Every
 * call in this file that sets one of these goes through the cgl* functions
 * below (sed-replaced call sites), so the cache always matches the context.
 * GS_GL_CACHE=0 passes everything through. A deleted texture is forgotten
 * (its name can come back for a new one). */
static struct {
    int on, valid;
    signed char en[3];                  /* DEPTH_TEST, BLEND, SCISSOR_TEST: -1 unknown */
    GLenum dfunc; int dmask; int cm[4];
    GLuint prog; GLenum unit; GLuint tex[16]; u16 tex_ok;
    GLuint vao; GLuint abuf; GLenum beq[2], bf[4]; int sc[4];
    u32 known;                          /* bits: 1 dfunc 2 dmask 4 cm 8 prog 16 unit 32 vao 64 abuf 128 beq 256 bf 512 scissor */
} gc = { .on = -1, .en = { -1, -1, -1 } };
static void cgl_reset(void) {
    if (gc.on == 0) return;
    if (gc.on < 0) { const char *e = getenv("GS_GL_CACHE"); gc.on = !(e && *e == '0'); }
    gc.en[0] = gc.en[1] = gc.en[2] = -1; gc.known = 0; gc.tex_ok = 0;
}
static int cap_ix(GLenum c) { return c == GL_DEPTH_TEST ? 0 : c == GL_BLEND ? 1 : c == GL_SCISSOR_TEST ? 2 : -1; }
static void cglEnable(GLenum c) {
    int k = cap_ix(c); if (gc.on && k >= 0) { if (gc.en[k] == 1) return; gc.en[k] = 1; }
    glEnable(c);
}
static void cglDisable(GLenum c) {
    int k = cap_ix(c); if (gc.on && k >= 0) { if (gc.en[k] == 0) return; gc.en[k] = 0; }
    glDisable(c);
}
#define CK(bit, cond, set) do { if (gc.on) { if ((gc.known & (bit)) && (cond)) return; gc.known |= (bit); set; } } while (0)
static void cglDepthFunc(GLenum f) { CK(1, gc.dfunc == f, gc.dfunc = f); glDepthFunc(f); }
static void cglDepthMask(GLboolean m) { CK(2, gc.dmask == (int)m, gc.dmask = m); glDepthMask(m); }
static void cglColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    CK(4, gc.cm[0] == (int)r && gc.cm[1] == (int)g && gc.cm[2] == (int)b && gc.cm[3] == (int)a, (gc.cm[0] = r, gc.cm[1] = g, gc.cm[2] = b, gc.cm[3] = a));
    glColorMask(r, g, b, a);
}
static void cglUseProgram(GLuint p) { CK(8, gc.prog == p, gc.prog = p); glUseProgram(p); }
static void cglActiveTexture(GLenum u) { CK(16, gc.unit == u, gc.unit = u); glActiveTexture(u); }
static void cglBindTexture(GLenum t, GLuint x) {
    if (gc.on && t == GL_TEXTURE_2D && (gc.known & 16)) {
        u32 k = gc.unit - GL_TEXTURE0;
        if (k < 16) { if ((gc.tex_ok >> k & 1) && gc.tex[k] == x) return; gc.tex[k] = x; gc.tex_ok |= (u16)(1u << k); }
    } else if (gc.on) gc.tex_ok = 0;
    glBindTexture(t, x);
}
static void cglDeleteTextures(GLsizei n, const GLuint *x) {
    for (GLsizei i = 0; i < n; i++) for (int k = 0; k < 16; k++) if (gc.tex[k] == x[i]) gc.tex_ok &= (u16)~(1u << k);
    glDeleteTextures(n, x);
}
static void cglBindVertexArray(GLuint a) { CK(32, gc.vao == a, gc.vao = a); glBindVertexArray(a); }
static void cglBindBuffer(GLenum t, GLuint b) {
    if (t == GL_ARRAY_BUFFER) CK(64, gc.abuf == b, gc.abuf = b);
    glBindBuffer(t, b);
}
static void cglBlendEquationSeparate(GLenum a, GLenum b) { CK(128, gc.beq[0] == a && gc.beq[1] == b, (gc.beq[0] = a, gc.beq[1] = b)); glBlendEquationSeparate(a, b); }
static void cglBlendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d) {
    CK(256, gc.bf[0] == a && gc.bf[1] == b && gc.bf[2] == c && gc.bf[3] == d, (gc.bf[0] = a, gc.bf[1] = b, gc.bf[2] = c, gc.bf[3] = d));
    glBlendFuncSeparate(a, b, c, d);
}
static void cglScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    CK(512, gc.sc[0] == x && gc.sc[1] == y && gc.sc[2] == w && gc.sc[3] == h, (gc.sc[0] = x, gc.sc[1] = y, gc.sc[2] = w, gc.sc[3] = h));
    glScissor(x, y, w, h);
}
#undef CK

/* ---- window --------------------------------------------------------------- */
static HWND wnd;
static HDC dc;
static int shown, S = 2;
/* want: the resolution setting, 1..SCALE_MAX or SCALE_MATCH. One word, written by the EE (menu) and only read
   by the GS thread, which makes S follow it at the next present (Codex) */
static volatile int want = 2, smax = SCALE_MAX;
static BOOL (WINAPI *swap_interval_fn)(int);
static int vsync_interval, frames_since_check;
static double swap_wait_ms;
static HGLRC glrc;
/* GS_RENDERER=vulkan, step 2 (NOTES "Vulkan back end"): the window shows the picture through a
   Vulkan swapchain (gs_vk.c); OpenGL draws in a hidden window of its own, and the present goes
   into an offscreen FBO that is read back and handed over. Falls back to OpenGL when Vulkan fails. */
static int vkmode; static HWND glwnd;
int gsvk_init(void); int gsvk_attach(HWND w); void gsvk_set_vsync(int on); void gsvk_present_pixels(const u32 *rgba, int w, int h, int repeat);
static u64 n_presents, n_present_gaps, n_present_gaps_late; static double present_gap_max;
static void choose_vsync(void);

/* FULL_* on the window's monitor (F11 or Alt+Enter: a window and back to the last of the other two) */
static RECT saved_rect; static volatile int is_full, last_full = FULL_ON;
int gsgl_extra_row(void) { return is_full == FULL_BORDERLESS; }   /* the client row below the monitor: no picture there */
static void set_fullscreen(HWND h, int on) {
    if (on == is_full) return;
    if (on) {
        if (!is_full) GetWindowRect(h, &saved_rect);
        MONITORINFO mi = { sizeof mi };
        GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongA(h, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top + (on == FULL_BORDERLESS), SWP_FRAMECHANGED);
    } else {
        SetWindowLongA(h, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPos(h, NULL, saved_rect.left, saved_rect.top, saved_rect.right - saved_rect.left,
                     saved_rect.bottom - saved_rect.top, SWP_FRAMECHANGED | SWP_NOZORDER);
    }
    is_full = on; if (on) last_full = on;
    LOG("gs: window mode: %s\n", ((const char *[]){ "window", "fullscreen", "borderless" })[on]);
}
static void toggle_fullscreen(HWND h) {
    set_fullscreen(h, is_full ? FULL_OFF : last_full);
}

int menu_on_key(WPARAM vk, LPARAM l); void menu_on_mouse(int click, int x, int y, int w, int h); int menu_save_pending(void);
int log_frames_ok(void);   /* kernel.c: log_level verbose keeps frame-timing lines to a few a second */
extern volatile LONG g_shot_request; void screenshot_save(u32 *pix, int w, int h, int bgra, int flip);
static volatile int close_pending;   /* WM_CLOSE seen; gsgl_pump acts on it */
/* mouse look (tenchu.ini mouse_look): a left click in the window captures the mouse (hidden, kept inside the
   window); raw mouse movement is added up here and pad.c turns the camera with it. Esc (the in-game menu),
   another window in front, or mouse_look 0 lets it go. */
static int mouse_click;            /* the click that captured the mouse is still down: no button of the game */
static int mouse_cap, mouse_raw;   /* mouse_raw: raw mouse input registered (capture only then) */
volatile LONG g_mouse_dx, g_mouse_dy, g_mouse_releases;   /* releases: pad.c drops the held tilt */
int gsgl_mouse_captured(void) { return mouse_cap; }
static void mouse_clip(HWND h) { RECT r; GetClientRect(h, &r); MapWindowPoints(h, NULL, (POINT *)&r, 2); ClipCursor(&r); }
static void mouse_capture(HWND h, int on) {
    if (on == mouse_cap) return;
    mouse_cap = on; mouse_click = on;
    if (on) { mouse_clip(h); while (ShowCursor(FALSE) >= 0) {} }
    else { InterlockedIncrement(&g_mouse_releases); ClipCursor(NULL); while (ShowCursor(TRUE) < 0) {} }
    InterlockedExchange(&g_mouse_dx, 0); InterlockedExchange(&g_mouse_dy, 0);
}
/* pad.c, once a poll: may mouse buttons bound to a control act? With mouse look on, only while the mouse is captured
   and after the capturing click is released; without it, while the pointer is over the picture */
int gsgl_mouse_buttons(void) {
    if (g_cfg.mouse_look && mouse_raw) {
        if (mouse_click && !(GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000)) mouse_click = 0;
        return mouse_cap && !mouse_click;
    }
    POINT p; RECT r;
    return GetCursorPos(&p) && WindowFromPoint(p) == wnd && ScreenToClient(wnd, &p) && GetClientRect(wnd, &r) && PtInRect(&r, p);
}
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_MOUSEMOVE || m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN) {   /* the in-game menu */
        RECT r; if (GetClientRect(h, &r)) menu_on_mouse(m == WM_LBUTTONDOWN ? 1 : m == WM_RBUTTONDOWN ? 2 : 0, (short)LOWORD(l), (short)HIWORD(l), r.right, r.bottom);
    }
    switch (m) {
    case WM_MOUSEACTIVATE: { extern volatile int g_menu_visible; if (g_menu_visible && LOWORD(l) == HTCLIENT) return MA_ACTIVATEANDEAT; break; }   /* the click that brings the window back chooses nothing */
    case WM_KEYDOWN:
        if (w == VK_F11) { toggle_fullscreen(h); return 0; }
        if (w == VK_F12) {   /* the screenshot key (screenshot.c): once a press, saved at the next present */
            extern volatile int g_menu_visible;
            if (l & (1 << 30)) return 0;   /* auto-repeat of a held key */
            if (g_menu_visible) LOG("screenshot: not taken while the menu is open\n");
            else g_shot_request = 1;
            return 0;
        }
        if (menu_on_key(w, l)) return 0;   /* Esc opens the in-game menu; while open it takes the keys */
        break;
    case WM_SYSKEYDOWN: if (w == VK_RETURN && (l & (1 << 29))) { toggle_fullscreen(h); return 0; } break;
    case WM_SYSCOMMAND: if ((w & 0xfff0) == SC_KEYMENU) return 0; break;   /* Alt can be bound: it must not stop the game in the window menu */
    case WM_LBUTTONDOWN: { extern volatile int g_menu_open; if (g_cfg.mouse_look && mouse_raw && !g_menu_open) mouse_capture(h, 1); return 0; }
    case WM_LBUTTONUP: mouse_click = 0; return 0;
    case WM_KILLFOCUS: mouse_capture(h, 0); break;
    case WM_INPUT:
        if (mouse_cap) {
            RAWINPUT ri; UINT sz = sizeof ri;
            if (GetRawInputData((HRAWINPUT)l, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
                ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                InterlockedExchangeAdd(&g_mouse_dx, ri.data.mouse.lLastX); InterlockedExchangeAdd(&g_mouse_dy, ri.data.mouse.lLastY);
            }
        }
        break;
    case WM_CLOSE:   /* handled by gsgl_pump: this message can arrive while the EE waits for the
                        graphics thread (a sent message), where exit()'s atexit gst_sync would wait for
                        that same thread (Codex) */
        close_pending = 1; return 0;
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); return 0; }
    case WM_ERASEBKGND: return 1;
    }
    return DefWindowProcA(h, m, w, l);
}

/* Which monitor the window opens on (tenchu.ini monitor; config.c monitor_choose; from Mat Hoffman 2 3ca5171):
 *   auto (the default, the old rule): the 3440x1440 monitor, else any non-primary one, else the primary one;
 *   primary: the primary one;
 *   anything else: the monitor of that exact name (from the monitor, e.g. "Dell AW3418DW"), then "Name#k" the
 *   k-th of that name, then the first whose name contains it, ignoring case; the primary one if none is connected.
 * One monitor: gsgl_init still fits the window into its work area. Windows' device names (\\.\DISPLAYn) change
 * between boots; the monitor's own name does not. */
static RECT mon_rect, prim_rect; static int mon_found, prim_found; static char mon_name[64], prim_name[64];
typedef struct { char name[64], key[72]; char dev[32]; RECT work; int primary, w, h; } mon_t;
static mon_t mons[16]; static int nmons;
static void friendly_name(const char *dev, char *out, size_t n) {   /* the monitor's own name for \\.\DISPLAYn */
    out[0] = 0;
    static DISPLAYCONFIG_PATH_INFO paths[128]; static DISPLAYCONFIG_MODE_INFO modes[256];   /* start-up only, one thread */
    UINT32 np = 0, nm = 0; LONG rc = ERROR_INSUFFICIENT_BUFFER;
    for (int tries = 0; tries < 3 && rc == ERROR_INSUFFICIENT_BUFFER; tries++) {   /* a dock or a monitor changing meanwhile */
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS || !np || np > 128 || nm > 256) return;
        rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths, &nm, modes, NULL);
    }
    if (rc != ERROR_SUCCESS) return;
    for (UINT32 i = 0; i < np; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME s = { 0 };
        s.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME; s.header.size = sizeof s;
        s.header.adapterId = paths[i].sourceInfo.adapterId; s.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&s.header) != ERROR_SUCCESS) continue;
        char sd[64] = ""; WideCharToMultiByte(CP_UTF8, 0, s.viewGdiDeviceName, -1, sd, sizeof sd, NULL, NULL);
        if (_stricmp(sd, dev)) continue;
        DISPLAYCONFIG_TARGET_DEVICE_NAME t = { 0 };
        t.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME; t.header.size = sizeof t;
        t.header.adapterId = paths[i].targetInfo.adapterId; t.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&t.header) == ERROR_SUCCESS && t.monitorFriendlyDeviceName[0]) {
            char full[256];   /* the whole name (64 wide characters at most), then cut to fit, always ended */
            if (WideCharToMultiByte(CP_UTF8, 0, t.monitorFriendlyDeviceName, -1, full, sizeof full, NULL, NULL) > 0)
                snprintf(out, n, "%s", full);
        }
        return;
    }
}
/* the Windows scaling of the monitor at r (96 = 100 %), and a window's outer size there; both calls are newer than
   Windows 8, so looked up */
static int mon_dpi(const RECT *r) {
    HMODULE d = LoadLibraryA("shcore.dll"); UINT x = 96, y = 96;
    HRESULT (WINAPI *f)(HMONITOR, int, UINT *, UINT *) = d ? (void *)GetProcAddress(d, "GetDpiForMonitor") : NULL;
    return f && SUCCEEDED(f(MonitorFromRect(r, MONITOR_DEFAULTTONEAREST), 0, &x, &y)) && x >= 96 ? (int)x : 96;
}
static void outer_rect(RECT *r, int dpi) {
    BOOL (WINAPI *f)(RECT *, DWORD, BOOL, DWORD, UINT) = (void *)GetProcAddress(GetModuleHandleA("user32.dll"), "AdjustWindowRectExForDpi");
    if (!f || !f(r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi)) AdjustWindowRect(r, WS_OVERLAPPEDWINDOW, FALSE);
}
static BOOL CALLBACK mon_cb(HMONITOR m, HDC d, LPRECT r, LPARAM p) {
    (void)d; (void)r; (void)p;
    MONITORINFOEXA mi; mi.cbSize = sizeof mi;
    if (!GetMonitorInfoA(m, (MONITORINFO *)&mi)) return TRUE;
    if (nmons >= 16) {   /* past the list: the primary one is still known */
        if (mi.dwFlags & MONITORINFOF_PRIMARY) { prim_rect = mi.rcWork; prim_found = 1; snprintf(prim_name, sizeof prim_name, "%s", mi.szDevice); }
        return TRUE;
    }
    mon_t *o = &mons[nmons++];
    snprintf(o->dev, sizeof o->dev, "%s", mi.szDevice);
    friendly_name(mi.szDevice, o->name, sizeof o->name);
    if (!o->name[0]) snprintf(o->name, sizeof o->name, "%s", mi.szDevice);   /* no name from the monitor */
    monitor_cut_name(o->name);
    o->work = mi.rcWork; o->primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    o->w = mi.rcMonitor.right - mi.rcMonitor.left; o->h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (o->primary) { prim_rect = mi.rcWork; prim_found = 1; snprintf(prim_name, sizeof prim_name, "%s", o->name); }
    return TRUE;
}
/* menu.c's Monitor row: the monitors found at start-up, by key (name, or "Name#k" for a repeated name) */
int gsgl_monitor_count(void) { return nmons; }
const char *gsgl_monitor_name(int i) { return i >= 0 && i < nmons ? mons[i].key : ""; }

/* menu.c: window state and settings it changes (EE thread, which owns the window) */
int gsgl_window_shown(void) { return wnd && shown; }
void gsgl_client_size(int *w, int *h) { RECT r = { 0 }; GetClientRect(wnd, &r); *w = r.right; *h = r.bottom; }   /* menu.c, MENU_TEST */
int gsgl_is_fullscreen(void) { return is_full; }
void gsgl_set_fullscreen(int on) { if (wnd && shown) set_fullscreen(wnd, on); }
static volatile int vsync_recheck;
void gsgl_recheck_vsync(void) { vsync_recheck = 1; }
void gsgl_request_scale(int s) { want = s; }
int gsgl_scale(void) { int s = want; return s == SCALE_MATCH ? S : s; }
int gsgl_scale_match(void) { return want == SCALE_MATCH; }
int gsgl_scale_max(void) { return smax; }
int gsgl_snaps_2d(void) { return S > 1 && !g_cfg.scaled_2d; }
int gsgl_has_focus(void) { return wnd && shown && GetForegroundWindow() == wnd; }

/* the window's close, at a safe point (the EE between frames or in the menu loop):
   settings changed in an open menu are kept; a failed save asks first (Codex) */
static void handle_close(void) {
    static int asking;   /* the box pumps messages: a second close while it is up is ignored */
    if (asking) return;
    mouse_capture(wnd, 0);   /* give the cursor back before any box or exit */
    LOG("gs: window closed\n");
    if (menu_save_pending() < 0) {
        asking = 1;
        int r = MessageBoxA(wnd, "Your menu settings could not be saved to tenchu.ini.\n\nClose the game anyway?", "Tenchu",
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
        asking = 0;
        if (r != IDYES) { LOG("gs: close cancelled (settings not saved)\n"); return; }
    }
    exit(0);
}
void gsgl_pump(void) {
    MSG m;
    /* PeekMessage alone is not enough: Windows marked the running game "not responding" for over a minute */
    MsgWaitForMultipleObjectsEx(0, NULL, 0, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
    if (mouse_cap) {   /* let go for the menu or another window; follow window moves and full screen */
        extern volatile int g_menu_visible;
        if (g_menu_visible || !g_cfg.mouse_look || GetForegroundWindow() != wnd) mouse_capture(wnd, 0); else mouse_clip(wnd);
    }
    if (close_pending) { close_pending = 0; handle_close(); }
}

/* WRC_WATCH_PID=<pid>: the launcher's program (launcher/ps2launcher.py run), which RecompLauncher's Close Game
 * ends. When that process ends, the game closes as by its window's close button: WM_CLOSE, handled at the game
 * thread's next message pump (never inside a memory card write), so menu settings, the Vulkan pipeline cache and the
 * log are saved. If the game is still running WATCH_WAIT_MS later it is ended. Before the window exists there is
 * nothing to save, so the game just ends. Read once, at the very start of main (gsgl_watch_program). From the Dave
 * Mirra 2 runtime (BMX2_WATCH_PID). */
#define WATCH_WAIT_MS 10000
/* The watch thread never takes the CRT's stderr lock: a thread hung while holding it must not hold up the fallback
   end (Codex). Its lines go straight to the log's OS handle, taken on the game thread at start-up. */
static HANDLE watch_log = INVALID_HANDLE_VALUE;
static void watch_say(const char *s) {
    DWORD n; if (watch_log != INVALID_HANDLE_VALUE) WriteFile(watch_log, s, (DWORD)strlen(s), &n, NULL);
}
static DWORD WINAPI watch_program(LPVOID p) {
    WaitForSingleObject((HANDLE)p, INFINITE);
    watch_say("gs: the program that started the game has ended: closing the game\n");
    /* the window may be in the middle of being made: wait up to 2 s for it (Codex) */
    HWND w = NULL;
    for (int i = 0; i < 40 && !(w = (HWND)InterlockedCompareExchangePointer((PVOID volatile *)&wnd, NULL, NULL)); i++) Sleep(50);
    if (!w) { watch_say("gs: no window yet: the game ends\n"); TerminateProcess(GetCurrentProcess(), 1); }
    PostMessageA(w, WM_CLOSE, 0, 0);
    Sleep(WATCH_WAIT_MS);
    watch_say("gs: the game did not close within 10 s: it was ended\n");
    TerminateProcess(GetCurrentProcess(), 1);
    return 0;
}
static ULONGLONG proc_created(HANDLE h) {
    FILETIME c, x, k, u;
    return GetProcessTimes(h, &c, &x, &k, &u) ? ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime : 0;
}
/* Fails closed: the launcher no longer keeps a kill job for a game that watches, so a game that cannot watch the
   launcher would outlive it. Any failure here (the launcher already gone, its id reused by another process, an
   unreadable start time, no thread) ends the game at once (Codex). */
void gsgl_watch_program(void) {
    const char *e = getenv("TENCHU_WATCH_PID");
    DWORD pid = e ? (DWORD)strtoul(e, NULL, 10) : 0;
    if (!pid) return;
    watch_log = (HANDLE)(intptr_t)_get_osfhandle(_fileno(stderr));
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    DWORD err = h ? 0 : GetLastError();
    ULONGLONG them = h ? proc_created(h) : 0, us = proc_created(GetCurrentProcess());
    if (!h || !them || !us || them > us) {
        LOG("gs: cannot watch the program that started the game (process %lu, error %lu: ended or replaced): the game ends\n",
            (unsigned long)pid, (unsigned long)err);
        if (h) CloseHandle(h);
        exit(1);
    }
    HANDLE t = CreateThread(NULL, 0, watch_program, h, 0, NULL);
    if (!t) { LOG("gs: cannot start the watch thread: the game ends\n"); CloseHandle(h); exit(1); }
    CloseHandle(t);
    LOG("gs: watching process %lu: the game closes when it ends\n", (unsigned long)pid);
}

/* ---- GL objects -------------------------------------------------------------- */
static GLuint prog, cprog, vao, vbo;
static struct {
    GLint rtsize, half, yoff, tex, tme, fst, tfx, tcc, linear, rt24, aem, tsize, tmap, wrap, region, ta0;
    GLint atst, aref, afail_pass, fge, fogcol, abe, csel, pabe, fba, abd, sgn, fix, snap;
    GLint mip[7], mxl, mmin, lcm, mipl, mipk, dstc, dstread;
} U;
static GLint cu_dst, cu_src, cu_tex, cu_alpha1;

static const char *vs_src =
    "#version 330 core\n"
    "layout(location=0) in vec3 a_pos;\n"
    "layout(location=1) in vec4 a_col;\n"
    "layout(location=2) in vec3 a_tex;\n"
    "layout(location=3) in float a_fog;\n"
    "uniform vec2 u_rtsize; uniform float u_half; uniform float u_yoff;\n"
    "noperspective out vec4 v_col; noperspective out vec3 v_tex; noperspective out float v_fog; noperspective out float v_z;\n"
    "void main() {\n"
    "  vec2 p = vec2(a_pos.x + u_half, a_pos.y + u_yoff + u_half) / u_rtsize * 2.0 - 1.0;\n"
    "  gl_Position = vec4(p, 0.0, 1.0);\n"
    "  v_col = a_col; v_tex = a_tex; v_fog = a_fog; v_z = a_pos.z;\n"
    "}\n";

static const char *fs_src =
    "#version 330 core\n"
    "noperspective in vec4 v_col; noperspective in vec3 v_tex; noperspective in float v_fog; noperspective in float v_z;\n"
    "layout(location=0, index=0) out vec4 o_col;\n"
    "layout(location=0, index=1) out vec4 o_fac;\n"
    "uniform sampler2D u_tex, u_mip1, u_mip2, u_mip3, u_mip4, u_mip5, u_mip6;\n"
    "uniform sampler2D u_dstc; uniform int u_dstread;\n"
    "uniform int u_mxl, u_mmin, u_lcm, u_mipl; uniform float u_mipk;\n"
    "uniform int u_tme, u_fst, u_tfx, u_tcc, u_linear, u_rt24, u_aem;\n"
    "uniform vec2 u_tsize; uniform vec4 u_tmap; uniform ivec2 u_wrap; uniform ivec4 u_region; uniform float u_ta0;\n"
    "uniform int u_atst, u_aref, u_afail_pass, u_fge; uniform vec3 u_fogcol;\n"
    "uniform int u_abe, u_csel, u_pabe, u_fba; uniform ivec4 u_abd; uniform ivec2 u_sgn; uniform float u_fix;\n"
    "uniform int u_snap;\n"
    "ivec2 g_sub = ivec2(0);\n"   /* a drawn picture: which sample of its S x S block this pixel takes */
    "int wrapc(int c, int m, int mn, int mx, int sz) {\n"
    "  if (m == 0) return c & (sz - 1);\n"
    "  if (m == 1) return clamp(c, 0, sz - 1);\n"
    "  if (m == 2) return clamp(c, mn, mx);\n"
    "  return (c & mn) | mx;\n"
    "}\n"
    "vec4 fetchl(int l, ivec2 c) {\n"
    "  ivec2 sz = max(ivec2(u_tsize) >> l, ivec2(1));\n"
    "  ivec4 rg = (l == 0 || (u_wrap.x == 3 && u_mmin != 8)) ? u_region : (u_region >> l);\n"
    "  c.x = wrapc(c.x, u_wrap.x, rg.x, rg.y, sz.x);\n"
    "  c.y = wrapc(c.y, u_wrap.y, rg.z, rg.w, sz.y);\n"
    "  vec4 t;\n"
    "  if (l == 0) t = texelFetch(u_tex, clamp(ivec2(vec2(c) * u_tmap.xy + u_tmap.zw) + g_sub, ivec2(0), textureSize(u_tex, 0) - 1), 0);\n"
    "  else if (u_mmin == 8) t = texelFetch(u_tex, min(c, sz - 1), l);\n"   /* a texture pack: the levels are in one image */
    "  else if (l == 1) t = texelFetch(u_mip1, c, 0); else if (l == 2) t = texelFetch(u_mip2, c, 0);\n"
    "  else if (l == 3) t = texelFetch(u_mip3, c, 0); else if (l == 4) t = texelFetch(u_mip4, c, 0);\n"
    "  else if (l == 5) t = texelFetch(u_mip5, c, 0); else t = texelFetch(u_mip6, c, 0);\n"
    "  t = floor(t * 255.0 + 0.5);\n"
    "  if (u_rt24 == 1 && l == 0) t.a = (u_aem == 1 && t.r + t.g + t.b == 0.0) ? 0.0 : u_ta0;\n"
    "  return t;\n"
    "}\n"
    "vec4 fetch(ivec2 c) { return fetchl(0, c); }\n"
    "vec4 samplef(int l, vec2 uv0, bool lin) {\n"
    "  vec2 uv = uv0 / float(1 << l);\n"
    "  if (!lin) return fetchl(l, ivec2(floor(uv)));\n"
    "  vec2 p = uv - 0.5; ivec2 i = ivec2(floor(p)); vec2 f = p - floor(p);\n"
    "  return mix(mix(fetchl(l, i), fetchl(l, i + ivec2(1, 0)), f.x), mix(fetchl(l, i + ivec2(0, 1)), fetchl(l, i + ivec2(1, 1)), f.x), f.y);\n"
    "}\n"
    "vec4 samplel(int l, vec2 uv0, bool lin) { return floor(samplef(l, uv0, lin)); }\n"
    /* a drawn picture that changes size (Tenchu's water: the screen copied to a quarter, rows shaken, laid back over it):
       smooth between all its S x S samples, so the copies keep the picture's full detail */
    "int edgeq(int q, int m, int mn, int mx, int sz, int s) { return m == 1 ? clamp(q, 0, sz * s - 1) : m == 2 ? clamp(q, mn * s, mx * s + s - 1) : q; }\n"
    "vec4 fetchrt(ivec2 q) {\n"
    "  q.x = edgeq(q.x, u_wrap.x, u_region.x, u_region.y, int(u_tsize.x), int(u_tmap.x));\n"
    "  q.y = edgeq(q.y, u_wrap.y, u_region.z, u_region.w, int(u_tsize.y), int(u_tmap.y));\n"
    "  ivec2 c = ivec2(floor(vec2(q) / u_tmap.xy)); g_sub = q - c * ivec2(u_tmap.xy); return fetchl(0, c); }\n"
    "vec4 samplert(vec2 uv, bool lin) {\n"
    "  if (!lin) return fetchrt(ivec2(floor(uv * u_tmap.xy + 0.001)));\n"
    "  vec2 p = (uv - 0.5) * u_tmap.xy; ivec2 i = ivec2(floor(p)); vec2 f = p - floor(p);\n"
    "  vec4 a = fetchrt(i), b = fetchrt(i + ivec2(1, 0)), c = fetchrt(i + ivec2(0, 1)), d = fetchrt(i + ivec2(1, 1));\n"
    "  vec4 r = mix(mix(a, b, f.x), mix(c, d, f.x), f.y);\n"
    "  if (u_atst == 5 && u_aref > 0) {\n"   /* cut out by alpha: an empty sample gives no colour (dark lines round posts in the pond) */
    "    vec4 w = vec4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y) * vec4(greaterThan(vec4(a.a, b.a, c.a, d.a), vec4(0.0)));\n"
    "    float s = w.x + w.y + w.z + w.w; if (s > 0.0) r.rgb = (a.rgb * w.x + b.rgb * w.y + c.rgb * w.z + d.rgb * w.w) / s;\n"
    "  }\n"
    "  return floor(r + 0.01);\n"
    "}\n"
    /* a texture pack's picture: its own mip levels, chosen by texels a pixel. Up to 4 samples along the longer side
       of the pixel's footprint: one alone blurs ground and walls seen at a slant */
    "vec4 samplehd(vec2 uv, vec2 dx, vec2 dy) {\n"
    /* the pixel is an ellipse in the texture: mj and mn its half axes, ax along the longer one */
    "  float e = dot(dx, dx) + dot(dy, dy), d = 2.0 * abs(dx.x * dy.y - dx.y * dy.x);\n"
    "  float p1 = sqrt(e + d), p2 = sqrt(max(e - d, 0.0)), mj = 0.5 * (p1 + p2), mn = 0.5 * (p1 - p2);\n"
    "  float u = dx.x * dx.x + dy.x * dy.x - dx.y * dx.y - dy.y * dy.y, v = 2.0 * (dx.x * dx.y + dy.x * dy.y);\n"
    "  float an = abs(u) + abs(v) > 0.0 ? 0.5 * atan(v, u) : 0.0; vec2 ax = vec2(cos(an), sin(an)) * mj;\n"
    "  float mi = max(max(mn, mj / 4.0), 1.0); int n = int(clamp(ceil(mj / mi - 0.01), 1.0, 4.0));\n"
    "  float lod = clamp(log2(mi), 0.0, float(u_mxl)); int l0 = int(floor(lod)); float f = lod - floor(lod);\n"
    "  ax /= float(n); vec4 t = vec4(0.0);\n"
    "  for (int i = 0; i < n; i++) {\n"
    "    vec2 p = uv + ax * (float(i) - 0.5 * float(n - 1));\n"
    "    vec4 q = samplef(l0, p, l0 > 0 || mj > 1.0 || u_linear == 1);\n"
    "    if (f > 0.0) q = mix(q, samplef(min(l0 + 1, u_mxl), p, true), f);\n"
    "    t += q;\n"
    "  }\n"
    "  return floor(t / float(n) + 0.01);\n"
    "}\n"
    "bool atest(float a) {\n"
    "  int ia = int(a);\n"
    "  if (u_atst == 0) return false; if (u_atst == 1) return true;\n"
    "  if (u_atst == 2) return ia < u_aref; if (u_atst == 3) return ia <= u_aref;\n"
    "  if (u_atst == 4) return ia == u_aref; if (u_atst == 5) return ia >= u_aref;\n"
    "  if (u_atst == 6) return ia > u_aref; return ia != u_aref;\n"
    "}\n"
    "void main() {\n"
    "  vec4 col = floor(v_col);\n"
    "  if (u_tme == 1) {\n"
    "    vec2 uv = u_fst == 1 ? v_tex.xy : v_tex.xy / v_tex.z * u_tsize;\n"
    "    vec2 tdx = dFdx(uv), tdy = dFdy(uv);\n"
    "    float gx = length(tdx) * u_tmap.x, gy = length(tdy) * u_tmap.x;\n"   /* samples a pixel; 0 = the same all along (a line's thickness) */
    "    bool resized = u_snap > 1 && u_tmap.x > 1.0 && u_mxl == 0 && ((gx > 0.01 && abs(gx - 1.0) > 0.01) || (gy > 0.01 && abs(gy - 1.0) > 0.01));\n"
    "    if (u_snap > 1 && !resized) {\n"   /* address the texture as at the block's GS sample point */
    "      ivec2 k = ivec2(gl_FragCoord.xy) % u_snap; vec2 d = tdx * float(k.x) + tdy * float(k.y);\n"
    "      uv -= d;\n"
    "      if (u_tmap.x > 1.0) g_sub = ivec2(floor(d * u_tmap.xy + 0.001));\n"   /* and keep the drawn picture's detail */
    "    }\n"
    "    vec4 t;\n"
    "    float lod = u_lcm == 1 ? u_mipk : log2(1.0 / max(abs(u_fst == 1 ? 1.0 : v_tex.z), 1e-30)) * float(1 << u_mipl) + u_mipk;\n"
    "    if (resized) t = samplert(uv, u_linear == 1);\n"
    "    else if (u_snap == -1) {\n"   /* a 3D surface with a pattern composed from a texture pack: its S x S detail near, one sample a pixel far */
    "      float far = clamp(log2(max(max(gx, gy), 1e-6)) / log2(u_tmap.x), 0.0, 1.0);\n"
    "      t = samplert(uv, true); g_sub = ivec2(0);\n"
    "      if (far > 0.0) t = floor(mix(t, samplel(0, uv, true), far) + 0.01);\n"
    "    }\n"
    "    else if (u_mmin == 8) t = samplehd(uv, tdx, tdy);\n"
    "    else if (u_mxl == 0 || lod <= 0.0) t = samplel(0, uv, u_linear == 1);\n"
    "    else {\n"
    "      bool inlin = u_mmin == 4 || u_mmin == 5, between = u_mmin == 3 || u_mmin == 5;\n"
    "      lod = min(lod, float(u_mxl));\n"
    "      if (between) {\n"
    "        int l0 = int(floor(lod)); int l1 = min(l0 + 1, u_mxl); float f = lod - floor(lod);\n"
    "        t = floor(mix(samplel(l0, uv, inlin), samplel(l1, uv, inlin), f));\n"
    "      } else t = samplel(min(int(floor(lod + 0.5)), u_mxl), uv, inlin);\n"
    "    }\n"
    "    vec4 r;\n"
    "    if (u_tfx == 0) { r.rgb = floor(t.rgb * col.rgb / 128.0); r.a = u_tcc == 1 ? floor(t.a * col.a / 128.0) : col.a; }\n"
    "    else if (u_tfx == 1) { r.rgb = t.rgb; r.a = u_tcc == 1 ? t.a : col.a; }\n"
    "    else { r.rgb = floor(t.rgb * col.rgb / 128.0) + col.a; r.a = u_tcc == 1 ? (u_tfx == 2 ? t.a + col.a : t.a) : col.a; }\n"
    "    col = min(r, vec4(255.0));\n"
    "  }\n"
    "  if (u_fge == 1) { float f = floor(v_fog * 255.0 + 0.5); col.rgb = floor((col.rgb * f + u_fogcol * (255.0 - f)) / 256.0); }\n"
    "  bool pass = atest(col.a);\n"
    "  if (u_afail_pass == 0 && !pass) discard;\n"
    "  if (u_afail_pass == 1 && pass) discard;\n"
    "  float aout = (u_fba == 1 && col.a < 128.0) ? col.a + 128.0 : col.a;\n"
    "  if ((u_pabe & 2) != 0) {\n"   /* DATE: the destination's alpha bit 7 must equal DATM (bit 2) */
    "    float da = floor(texelFetch(u_dstc, ivec2(gl_FragCoord.xy), 0).a * 255.0 + 0.5);\n"
    "    if ((da >= 128.0) != ((u_pabe & 4) != 0)) discard;\n"
    "  }\n"
    "  if (u_abe == 1 && !((u_pabe & 1) == 1 && col.a < 128.0)) {\n"
    "    float ad = u_dstread == 1 ? floor(texelFetch(u_dstc, ivec2(gl_FragCoord.xy), 0).a * 255.0 + 0.5) : 128.0;\n"
    "    float f = u_csel == 0 ? col.a / 128.0 : (u_csel == 2 ? u_fix / 128.0 : ad / 128.0);\n"
    "    float ks = float(u_abd.x) * f + float(u_abd.y);\n"
    "    float kd = float(u_abd.z) * f + float(u_abd.w);\n"
    "    if (u_sgn.x == 1) ks = -ks;\n"
    "    if (u_sgn.y == 1) kd = -kd;\n"
    "    o_col = vec4(col.rgb * max(ks, 0.0) / 255.0, aout / 255.0);\n"
    "    o_fac = vec4(vec3(max(kd, 0.0)), 0.0);\n"
    "  } else { o_col = vec4(col.rgb / 255.0, aout / 255.0); o_fac = vec4(0.0); }\n"
    "  gl_FragDepth = v_z;\n"
    "}\n";

static const char *cvs_src =
    "#version 330 core\n"
    "uniform vec4 u_dst; uniform vec4 u_src; out vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 c = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
    "  gl_Position = vec4(mix(u_dst.xy, u_dst.zw, c), 0.0, 1.0);\n"
    "  v_uv = mix(u_src.xy, u_src.zw, c);\n"
    "}\n";
static const char *cfs_src =
    "#version 330 core\n"
    "uniform sampler2D u_tex; uniform int u_alpha1; in vec2 v_uv; out vec4 o;\n"
    "void main() { o = texture(u_tex, v_uv); if (u_alpha1 == 1) o.a = 1.0; }\n";

static GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[2048]; glGetShaderInfoLog(s, sizeof log, NULL, log); LOG("gs: shader error:\n%s\n", log); return 0; }
    return s;
}
static GLuint link(const char *vs, const char *fs) {
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) return 0;
    GLuint p = glCreateProgram();
    glAttachShader(p, v); glAttachShader(p, f); glLinkProgram(p);
    GLint ok; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[2048]; glGetProgramInfoLog(p, sizeof log, NULL, log); LOG("gs: link error:\n%s\n", log); return 0; }
    return p;
}

static GLuint new_tex(int w, int h, GLenum ifmt, GLenum fmt, GLenum type) {
    GLuint t; glGenTextures(1, &t);
    cglBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, ifmt, w, h, 0, fmt, type, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

/* a scratch RGBA texture at least w x h, for uploads and the display fallback */
static GLuint stage_tex; static int stage_w, stage_h;
static void stage_ensure(int w, int h) {
    if (w <= stage_w && h <= stage_h) return;
    if (stage_tex) cglDeleteTextures(1, &stage_tex);
    stage_w = w > stage_w ? w : stage_w; stage_h = h > stage_h ? h : stage_h;
    stage_tex = new_tex(stage_w, stage_h, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);
}
/* a 1x FBO for reading targets back */
static GLuint rd_tex, rd_fbo; static int rd_w, rd_h;
static void rd_ensure(int w, int h) {
    if (w <= rd_w && h <= rd_h) return;
    if (rd_tex) cglDeleteTextures(1, &rd_tex);
    if (!rd_fbo) glGenFramebuffers(1, &rd_fbo);
    rd_w = w > rd_w ? w : rd_w; rd_h = h > rd_h ? h : rd_h;
    rd_tex = new_tex(rd_w, rd_h, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);
    glBindFramebuffer(GL_FRAMEBUFFER, rd_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rd_tex, 0);
}

/* ---- page generations (texture cache invalidation) ------------------------ */
static u32 page_gen[512];
static void bump_blocks(u32 b0, u32 b1) {
    for (u32 p = b0 >> 5; p <= (b1 >> 5) && p < (b0 >> 5) + 512; p++) page_gen[p & 511]++;
}
static u32 gen_of(u32 b0, u32 b1) {
    u32 g = 0;
    for (u32 p = b0 >> 5; p <= (b1 >> 5) && p < (b0 >> 5) + 512; p++) g += page_gen[p & 511] * (p + 1);
    return g;
}

u32 gsgl_vram_gen(u32 b0, u32 b1) { return gen_of(b0, b1); }   /* gs.c CLUT cache */

/* ---- render targets ---------------------------------------------------------- */
#define TH 1024          /* allocated height of every target in GS pixels */
#define NT 32
typedef struct {
    int used;
    u32 fbp, fbw, psm, w, hmax;
    dtex tex;
    int dirty;
    int hd;                  /* its last draw used a texture pack's picture: S x S real detail */
    u32 clean;               /* page rows already written back since the last draw */
    u64 synced_frame; u32 synced_rows;   /* rows written back for textures this frame (sync_for_texture) */
    u32 want_rows;                       /* page rows textures read this frame: captured at present */
    struct { u32 rows, y0, h; int pending; u64 frame; } cap[2];   /* async captures (sync_for_texture), buffers in the device */
    dtex ztex; u32 zbp;      /* depth attached now */
} target;
static target tg[NT];
/* local[x]: column x of this Z buffer was last written in local memory (a GS
 * transfer), not by a draw: gsgl_sync_z must not replace it with GPU depth */
typedef struct { int used; u32 zbp, w; dtex tex; u8 local[2048]; } ztarget;
static ztarget zt[16];

static int compat(u32 a, u32 b) {
    if ((a == PSMCT32 || a == PSMCT24) && (b == PSMCT32 || b == PSMCT24)) return 1;
    return a == b;
}
static int is_color_psm(u32 p) { return p == PSMCT32 || p == PSMCT24 || p == PSMCT16 || p == PSMCT16S; }
static u32 ppr_of(u32 fbw) { return fbw ? fbw : 1; }
static u32 page_h(u32 psm) { u32 pw, ph; gs_page_dims(psm, &pw, &ph); return ph; }
static void t_range(const target *t, u32 *b0, u32 *b1) {
    gs_rect_blocks(t->psm, t->fbp, t->fbw, 0, 0, t->w, t->hmax ? t->hmax : 1, b0, b1);
}
static int overlaps(const target *t, u32 b0, u32 b1) {
    if (!t->hmax) return 0;
    u32 t0, t1; t_range(t, &t0, &t1);
    return !(b1 < t0 || b0 > t1);
}

/* Find a target of the same layout that contains base bp at a page-row offset. */
static target *find_target(u32 bp, u32 bw, u32 psm, u32 *yoff) {
    for (int i = 0; i < NT; i++) {
        target *t = &tg[i];
        if (!t->used || t->fbw != bw || !compat(t->psm, psm)) continue;
        if (bp == t->fbp) { *yoff = 0; return t; }
        u32 row = 32 * ppr_of(bw);
        if (bp > t->fbp && (bp - t->fbp) % row == 0) {
            u32 y = (bp - t->fbp) / row * page_h(psm);
            if (y < t->hmax) { *yoff = y; return t; }
        }
    }
    return 0;
}


/* draw rgba pixels (w x h, rows top-down = GS order) into target rows at x, y */
static void blit_rgba(target *t, u32 x, u32 y, u32 w, u32 h, const u32 *pix) {
    dev_put_rgba(t->tex, (int)(t->w * S), TH * S, (int)(x * S), (int)(y * S), (int)(w * S), (int)(h * S), pix, (int)w, (int)h);
}

/* local memory (target layout) -> RGBA8 for the rows [y0, y1) */
u64 g_tw[8];   /* TW timers: rdtsc spent in read-backs, uploads, VBO puts, flushes */
static void target_upload_(target *t, u32 x0, u32 y0, u32 w, u32 h);
static void target_upload(target *t, u32 x0, u32 y0, u32 w, u32 h) {
    u64 _c = __rdtsc(); target_upload_(t, x0, y0, w, h); g_tw[1] += __rdtsc() - _c;
}
static void target_upload_(target *t, u32 x0, u32 y0, u32 w, u32 h) {
    if (y0 >= TH) return;
    if (y0 + h > TH) h = TH - y0;
    if (x0 + w > t->w) w = t->w - x0;
    if (!w || !h) return;
    u32 *pix = malloc((size_t)w * h * 4);
    if (!pix) { static int once; if (!once++) LOG("gs: out of memory for a target upload (%ux%u): skipped\n", w, h); return; }
    int c16 = t->psm == PSMCT16 || t->psm == PSMCT16S;
    for (u32 y = 0; y < h; y++) {
        u32 *row = pix + y * w;
        gs_read_row(t->psm, t->fbp, t->fbw, x0, y0 + y, w, row);
        if (c16) for (u32 x = 0; x < w; x++) {
            u32 v = row[x];
            row[x] = ((v & 31) << 3) | (((v >> 5) & 31) << 11) | (((v >> 10) & 31) << 19) | ((v & 0x8000) ? 0x80000000u : 0);
        }
    }
    blit_rgba(t, x0, y0, w, h, pix);
    free(pix);
}

/* read target rows [y0, y0+h) at 1x into rgba (w = t->w) */

static int exact_dl;   /* gsgl_sync_vram_exact: take the sub-pixel at the GS sample point */
static void target_read_(target *t, u32 x0, u32 y0, u32 w, u32 h, u32 *out);
static void target_read(target *t, u32 x0, u32 y0, u32 w, u32 h, u32 *out) {
    u64 _c = __rdtsc(); target_read_(t, x0, y0, w, h, out); g_tw[0] += __rdtsc() - _c;
}
static void target_read_(target *t, u32 x0, u32 y0, u32 w, u32 h, u32 *out) {
    dev_read_down(t->tex, S, (int)x0, (int)y0, (int)w, (int)h, exact_dl, out);
}

static u64 n_downloads, n_dl_rows, n_targets_made;
/* write target rows back to local memory. Only the page rows [pr0, pr1) that
 * were drawn since the last write-back are read from the GPU. */
static void target_download_rows(target *t, u32 pr0, u32 pr1) {
    if (!t->dirty || !t->hmax) { t->dirty = 0; return; }
    u32 ph = page_h(t->psm), nrows = (t->hmax + ph - 1) / ph;
    if (pr1 > nrows) pr1 = nrows;
    int s16 = t->psm == PSMCT16 || t->psm == PSMCT16S;
    for (u32 r = pr0; r < pr1; ) {
        if (t->clean & (1u << r)) { r++; continue; }
        u32 r2 = r;
        while (r2 < pr1 && !(t->clean & (1u << r2))) r2++;
        u32 w = t->w, y0 = r * ph, y1 = r2 * ph;
        if (y1 > t->hmax) y1 = t->hmax;
        u32 h = y1 - y0;
        u32 *pix = malloc((size_t)w * h * 4);
        { static int lg = -1; static u32 nl; extern const char *g_dl_why;
          if (lg < 0) lg = getenv("DL_LOG") ? atoi(getenv("DL_LOG")) : 0;
          if (lg && g_frame >= (u64)lg && nl++ < 400) LOG("dl: frame %llu %s fbp %x psm %x w %u rows %u-%u\n", (unsigned long long)g_frame, g_dl_why ? g_dl_why : "?", t->fbp, t->psm, w, y0, y1); }
        target_read(t, 0, y0, w, h, pix);
        for (u32 y = 0; y < h; y++) {
            const u32 *row = pix + (size_t)y * w;
            if (!s16) gs_write_row32(t->psm, t->fbp, t->fbw, y0 + y, w, row);
            else {
                u32 tmp[2048], n = w > 2048 ? 2048 : w;
                for (u32 x = 0; x < n; x++) {
                    u32 c = row[x];
                    tmp[x] = ((c >> 3) & 31) | (((c >> 11) & 31) << 5) | (((c >> 19) & 31) << 10) | ((c >> 31) << 15);
                }
                gs_write_row(t->psm, t->fbp, t->fbw, 0, y0 + y, n, tmp);
            }
        }
        free(pix);
        u32 b0, b1; gs_rect_blocks(t->psm, t->fbp, t->fbw, 0, y0, w, h, &b0, &b1); bump_blocks(b0, b1);
        for (u32 k = r; k < r2; k++) t->clean |= 1u << k;
        n_dl_rows += r2 - r;
        if (g_log_gs > 1) LOG("gs: download target %x rows %u-%u\n", t->fbp, y0, y1);
        r = r2;
    }
    n_downloads++;
    if (nrows >= 32 ? t->clean == 0xffffffffu : t->clean == (1u << nrows) - 1) t->dirty = 0;
}
static void target_download(target *t) { target_download_rows(t, 0, 32); }

/* page rows of t that memory blocks [b0, b1] can touch */
static void rows_for_blocks(const target *t, u32 b0, u32 b1, u32 *pr0, u32 *pr1) {
    u32 row = 32 * ppr_of(t->fbw);
    *pr0 = b0 > t->fbp ? (b0 - t->fbp) / row : 0;
    *pr1 = b1 >= t->fbp ? (b1 - t->fbp) / row + 1 : 0;
}

static void target_free(target *t) {
    dev_async_free(t);
    dev_tex_free(t->tex);
    if (g_log_gs) LOG("gs: drop target %x fbw %u psm %x\n", t->fbp, t->fbw, t->psm);
    memset(t, 0, sizeof *t);
}

/* targets other than keep that overlap [b0, b1] give their drawing back to memory and go */
static void evict_overlapping(target *keep, u32 b0, u32 b1) {
    for (int i = 0; i < NT; i++)
        if (tg[i].used && &tg[i] != keep && overlaps(&tg[i], b0, b1)) { target_download(&tg[i]); target_free(&tg[i]); }
}

static u32 round_rows(u32 psm, u32 y) {
    u32 ph = page_h(psm);
    y = (y + ph - 1) / ph * ph;
    return y > TH ? TH : y;
}

/* GPU page handoff. WRC draws two pictures at FBP 0 each frame, 256 wide
 * (FBW 4) and 512 wide (FBW 8). A new target used to read the old one back
 * to local memory (a synchronous glReadPixels: the GS stage waited on the GPU
 * ~40% of a stage frame) and upload it again. A page keeps its inner layout
 * at any FBW, so for the same 32-bit format the old target's drawn pages are
 * copied on the GPU, page by page, to where they lie in the new one. Only
 * page rows of the old target with a page outside the new one are read back.
 * GS_HANDOFF=0 turns it off. */
static u64 n_handoff_pages, n_handoff_rows_dl;
static int handoff_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("GS_HANDOFF"); on = !(e && *e == '0'); } return on; }
/* only between widths (same-width overlaps, like double buffers drawn a little
   past 224 lines, keep the read-back: growing there slowed the boot movies) */
static int handoff_ok(const target *o, u32 fbp, u32 fbw, u32 psm) {
    return o->psm == psm && (psm == PSMCT32 || psm == PSMCT24) && o->fbw != fbw && o->fbp % 32 == fbp % 32 && o->fbp >= fbp;
}
static void handoff_from(target *t, target *o) {
    u32 ph = page_h(o->psm), nrows = (o->hmax + ph - 1) / ph;
    for (u32 r = 0; r < nrows && r < 32; r++) {
        if (o->clean & (1u << r)) continue;          /* local memory already exact: t's upload has it */
        int outside = 0;
        for (u32 px = 0; px < ppr_of(o->fbw); px++) {
            u32 blk = o->fbp + (r * ppr_of(o->fbw) + px) * 32;
            if (blk < t->fbp) { outside = 1; continue; }
            u32 q = (blk - t->fbp) / 32, tx = q % ppr_of(t->fbw), ty = q / ppr_of(t->fbw);
            if (ty * ph >= t->hmax || ty >= 32) { outside = 1; continue; }
            u32 h = ph; if (r * ph + h > o->hmax) h = o->hmax - r * ph;
            dev_copy_rect(o->tex, (int)(px * 64 * S), (int)(r * ph * S), t->tex, (int)(tx * 64 * S), (int)(ty * ph * S), 64 * S, (int)(h * S));
            t->dirty = 1; t->clean &= ~(1u << ty);
            n_handoff_pages++;
        }
        if (outside) { target_download_rows(o, r, r + 1); n_handoff_rows_dl++; }
    }
}

extern int g_vkdev;
/* the largest scale the device's textures allow: a target is TH (1024) lines of GS pixels */
int vkd_max_dim(void);
static int max_scale(void) {
    static int m;
    if (!m) {
        int dim = 0;
        if (g_vkdev) dim = vkd_max_dim(); else glGetIntegerv(GL_MAX_TEXTURE_SIZE, &dim);
        m = dim / TH; if (m < 1) m = 1; if (m > SCALE_MAX) m = SCALE_MAX;
        if (m < SCALE_MAX) LOG("gs: this device's textures allow %dx at most\n", m);
        smax = m;
    }
    return m;
}
static target *target_create(u32 fbp, u32 fbw, u32 psm, u32 rows) {
    target *t = 0;
    for (int i = 0; i < NT; i++) if (!tg[i].used) { t = &tg[i]; break; }
    if (!t) { t = &tg[0]; target_download(t); target_free(t); }
    t->used = 1; t->fbp = fbp; t->fbw = fbw; t->psm = psm;
    t->w = (fbw ? fbw : 1) * 64; t->hmax = round_rows(psm, rows);
    u32 b0, b1; t_range(t, &b0, &b1);
    /* t grows to hold every drawn page of such an old target, so none is read back;
       to at most twice its height (a full-VRAM boot clear grew it to 1024 lines and
       every later upload then overlapped it), else the old read-back runs */
    int ho = handoff_on(); u32 h0 = t->hmax;
    for (int pass = 0; ho && pass < 4; pass++) {
        u32 need = t->hmax, ph = page_h(psm);
        for (int i = 0; i < NT; i++) {
            target *o = &tg[i];
            if (!o->used || o == t || !o->dirty || !overlaps(o, b0, b1)) continue;
            if (!handoff_ok(o, fbp, fbw, psm)) continue;
            u32 onr = (o->hmax + ph - 1) / ph;
            u32 qend = (o->fbp - fbp) / 32 + onr * ppr_of(o->fbw);          /* pages of t up to o's last one */
            u32 rows_t = (qend + ppr_of(fbw) - 1) / ppr_of(fbw) * ph;
            if (rows_t > need) need = rows_t;
        }
        need = round_rows(psm, need);
        if (need <= t->hmax) break;
        if (need > 2 * h0) { ho = 0; t->hmax = h0; t_range(t, &b0, &b1); break; }
        t->hmax = need; t_range(t, &b0, &b1);
    }
    /* overlapping targets that can hand their pages over on the GPU stay until t exists */
    for (int i = 0; i < NT; i++) {
        target *o = &tg[i];
        if (!o->used || o == t || !overlaps(o, b0, b1)) continue;
        if (ho && handoff_ok(o, fbp, fbw, psm)) continue;
        target_download(o); target_free(o);
    }
    if (S > max_scale()) S = max_scale();   /* before the first target: nothing is made at S yet */
    t->tex = dev_tex_new((int)(t->w * S), TH * S, DF_RGBA8);
    dev_clear_color(t->tex, 0, 0, 0, 0);
    target_upload(t, 0, 0, t->w, t->hmax);
    { u32 nr = (t->hmax + page_h(psm) - 1) / page_h(psm); t->clean = nr >= 32 ? ~0u : (1u << nr) - 1; }   /* the GPU copy equals local memory */
    for (int i = 0; i < NT; i++) {
        target *o = &tg[i];
        if (!o->used || o == t || !overlaps(o, b0, b1)) continue;
        if (o->dirty) {
            static int lg = -1; static u32 nl; if (lg < 0) lg = getenv("HANDOFF_LOG") != 0;
            if (lg && nl++ < 60) LOG("gs: frame %llu hand over target %x fbw %u rows %u -> %x fbw %u rows %u\n", (unsigned long long)g_frame, o->fbp, o->fbw, o->hmax, t->fbp, t->fbw, t->hmax);
            handoff_from(t, o);
        }
        target_free(o);
    }
    n_targets_made++;
    if (g_log_gs) LOG("gs: new target %x fbw %u psm %x rows %u\n", fbp, fbw, psm, t->hmax);
    return t;
}

static void target_grow(target *t, u32 rows) {
    rows = round_rows(t->psm, rows);
    if (rows <= t->hmax) return;
    u32 b0, b1; gs_rect_blocks(t->psm, t->fbp, t->fbw, 0, t->hmax, t->w, rows - t->hmax, &b0, &b1);
    evict_overlapping(t, b0, b1);
    target_upload(t, 0, t->hmax, t->w, rows - t->hmax);
    t->hmax = rows;
}

static dtex depth_for(target *t, u32 zbp) {
    for (int i = 0; i < 16; i++) if (zt[i].used && zt[i].zbp == zbp && zt[i].w == t->w) return zt[i].tex;
    int k = 0;
    for (int i = 0; i < 16; i++) if (!zt[i].used) { k = i; break; }
    if (zt[k].used) dev_tex_free(zt[k].tex);
    zt[k].used = 1; zt[k].zbp = zbp; zt[k].w = t->w; memset(zt[k].local, 0, sizeof zt[k].local);
    zt[k].tex = dev_tex_new((int)(t->w * S), TH * S, DF_D32F);
    dev_clear_depth(t->tex, zt[k].tex, 0.0f);
    t->ztex = zt[k].tex; t->zbp = zbp;
    if (g_log_gs) LOG("gs: new z buffer %x for target %x\n", zbp, t->fbp);
    return zt[k].tex;
}

/* ---- texture cache --------------------------------------------------------- */
#define NTC 512
typedef struct {
    int used;
    u32 tbp, tbw, tpsm, tw, th, cbp, cpsm, csa, clut_hash, ta0, ta1, aem;
    u32 gen; u64 stamp;
    u64 hash;                      /* of the decoded pixels: a texture pack's file name (0 = not needed) */
    u64 vhash;                     /* hash of the local memory blocks it was decoded from (0 = none) */
    dtex tex;
} tcache;
static tcache tc[NTC];
static tcache *tc_last = tc;       /* the entry texture_from_memory gave last */
static u64 tc_clock, n_decodes, n_same_content;

/* Mat Hoffman 2 uploads its textures again every frame (one per VIF1
 * interrupt), mostly with the same bytes: the page generation then changes
 * but the content does not. Hashing the blocks (a linear read) is much
 * cheaper than the swizzled decode and the GL upload it saves. */
static u64 vram_hash(u32 b0, u32 b1) {
    if (b1 < b0 || (u64)(b1 - b0 + 1) * 256 > (1u << 20)) return 0;
    const u64 *p = (const u64 *)(gs_vram + (size_t)(b0 & 16383) * 256);
    size_t n = (size_t)(b1 - b0 + 1) * 32;
    if ((b0 & 16383) * 256 + n * 8 > GS_VRAM_SIZE) return 0;
    u64 h = 0x9e3779b97f4a7c15ull ^ ((u64)b0 << 32 | b1);
    for (size_t i = 0; i < n; i += 4) {
        h = (h ^ p[i]) * 0xff51afd7ed558ccdull; h ^= h >> 29;
        h += p[i + 1] * 0xc4ceb9fe1a85ec53ull;
        h = (h ^ p[i + 2]) * 0x9e3779b97f4a7c15ull; h ^= h >> 31;
        h += p[i + 3];
    }
    return h | 1;
}

static void sync_for_texture(u32 b0, u32 b1);
#define TC_KEY_EQ(e, s) ((e)->tbp == (s)->tbp && (e)->tbw == (s)->tbw && (e)->tpsm == (s)->tpsm && (e)->tw == (s)->tw && \
    (e)->th == (s)->th && (e)->cbp == (s)->cbp && (e)->cpsm == (s)->cpsm && (e)->csa == (s)->csa && \
    (e)->clut_hash == (s)->clut_hash && (e)->ta0 == (s)->ta0 && (e)->ta1 == (s)->ta1 && (e)->aem == (s)->aem)
/* hint: the entry a key's hash found last time. A key has at most one entry
 * (a match is decoded in place), so a matching hint is what the scan finds. */
static u16 tc_hint[1024];
static dtex texture_from_memory(const gs_draw_state *s) {
    u32 b0, b1; gs_rect_blocks(s->tpsm, s->tbp, s->tbw, 0, 0, 1u << s->tw, 1u << s->th, &b0, &b1);
    sync_for_texture(b0, b1);
    u32 g = gen_of(b0, b1);
    u32 hk = s->tbp * 2654435761u ^ s->tbw * 40503u ^ s->tpsm * 97u ^ s->tw * 13u ^ s->th * 7u ^ s->cbp * 2246822519u ^
             s->cpsm * 31u ^ s->csa * 101u ^ s->clut_hash ^ s->ta0 * 3u ^ s->ta1 * 5u ^ s->aem * 11u;
    hk = (hk ^ (hk >> 15)) & 1023;
    tcache *free_e = 0, *old = &tc[0];
    {
        tcache *e = &tc[tc_hint[hk]];
        if (e->used && TC_KEY_EQ(e, s)) {
            e->stamp = ++tc_clock;
            if (e->gen == g) return (tc_last = e)->tex;
            old = e;
            goto decode;
        }
    }
    for (int i = 0; i < NTC; i++) {
        tcache *e = &tc[i];
        if (!e->used) { if (!free_e) free_e = e; continue; }
        if (TC_KEY_EQ(e, s)) {
            e->stamp = ++tc_clock;
            tc_hint[hk] = (u16)i;
            if (e->gen == g) return (tc_last = e)->tex;
            old = e; free_e = 0;   /* same texture, stale: decode into it */
            goto decode;
        }
        if (e->stamp < old->stamp) old = e;
    }
    if (free_e) old = free_e;
    tc_hint[hk] = (u16)(old - tc);
decode:;
    tcache *e = old;
    u64 vh = vram_hash(b0, b1);
    if (vh && e->used && e->vhash == vh && TC_KEY_EQ(e, s)) {   /* uploaded again, same bytes */
        e->gen = g; n_same_content++;
        return (tc_last = e)->tex;
    }
    e->vhash = vh;
    u32 w = 1u << s->tw, h = 1u << s->th;
    if (!e->used || e->tw != s->tw || e->th != s->th) {
        if (e->used) dev_tex_free(e->tex);
        e->tex = dev_tex_new((int)w, (int)h, DF_RGBA8);
    }
    e->used = 1; e->tbp = s->tbp; e->tbw = s->tbw; e->tpsm = s->tpsm; e->tw = s->tw; e->th = s->th;
    e->cbp = s->cbp; e->cpsm = s->cpsm; e->csa = s->csa; e->clut_hash = s->clut_hash;
    e->ta0 = s->ta0; e->ta1 = s->ta1; e->aem = s->aem; e->gen = g; e->stamp = ++tc_clock;
    u32 *pix = malloc((size_t)w * h * 4);
    gs_decode_texture(s, pix);
    /* only palette textures: all the disc's are (tools/hdextract.py). True colour is a movie's picture, new each frame */
    e->hash = texpack_active() && s->tpsm >= PSMT8 && s->tpsm <= PSMT4HH ? texpack_hash(pix, w, h) : 0;
    if (e->hash) texpack_dump(e->hash, pix, w, h);
    dev_tex_upload(e->tex, 0, 0, (int)w, (int)h, pix);
    free(pix);
    n_decodes++;
    return (tc_last = e)->tex;
}

/* ---- batching ------------------------------------------------------------------ */
#define MAXV 65536
static gs_vertex vb[MAXV];
static u32 nv;
static u8 vrun[MAXV / 3 + 1];   /* per triangle: gsgl_draw's run */
static int run_next;            /* the run of the draw that causes this flush */
static gs_draw_state cur;
static int have;
static dtex fb_tex; static int fb_w, fb_h;   /* copy of a target that is drawn and sampled at once */
static u64 n_batches, n_draw_verts, n_culled, n_mip_batches, n_mip_skip0;
/* 1x1 black: level 0 of a mipmapped batch that never samples it */
static dtex dummy_tex(void) {
    static dtex t;
    if (!t) { u32 z = 0; t = dev_tex_new(1, 1, DF_RGBA8); dev_tex_upload(t, 0, 0, 1, 1, &z); }
    return t;
}

/* Uniforms of the draw program: set only when the value changes (the GL
 * driver was most of the frame time with ~25 glUniform calls per batch). */
static u32 ucache[128][4]; static u8 uvalid[128];
static int uchg(GLint loc, u32 a, u32 b, u32 c, u32 d) {
    if (loc < 0) return 0;
    if (loc >= 128) return 1;
    u32 *e = ucache[loc];
    if (uvalid[loc] && e[0] == a && e[1] == b && e[2] == c && e[3] == d) return 0;
    e[0] = a; e[1] = b; e[2] = c; e[3] = d; uvalid[loc] = 1;
    return 1;
}
static inline u32 fb(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static void U1i(GLint l, GLint a) { if (uchg(l, (u32)a, 0, 0, 0)) glUniform1i(l, a); }
static void U2i(GLint l, GLint a, GLint b) { if (uchg(l, (u32)a, (u32)b, 0, 0)) glUniform2i(l, a, b); }
static void U4i(GLint l, GLint a, GLint b, GLint c, GLint d) { if (uchg(l, (u32)a, (u32)b, (u32)c, (u32)d)) glUniform4i(l, a, b, c, d); }
static void U1f(GLint l, float a) { if (uchg(l, fb(a), 0, 0, 0)) glUniform1f(l, a); }
static void U2f(GLint l, float a, float b) { if (uchg(l, fb(a), fb(b), 0, 0)) glUniform2f(l, a, b); }
static void U3f(GLint l, float a, float b, float c) { if (uchg(l, fb(a), fb(b), fb(c), 0)) glUniform3f(l, a, b, c); }
static void U4f(GLint l, float a, float b, float c, float d) { if (uchg(l, fb(a), fb(b), fb(c), fb(d))) glUniform4f(l, a, b, c, d); }

/* Vertex ring: batches are appended to one big buffer, orphaned when full,
 * instead of a glBufferData per batch. Returns the first vertex index. */
#define VBO_BYTES (16u << 20)
static u32 vbo_off = VBO_BYTES;   /* first put allocates */
static GLint vbo_put_(const gs_vertex *v, u32 n);
static GLint vbo_put(const gs_vertex *v, u32 n) {
    u64 _c = __rdtsc(); GLint r = vbo_put_(v, n); g_tw[2] += __rdtsc() - _c; return r;
}
static GLint vbo_put_(const gs_vertex *v, u32 n) {
    u32 bytes = n * (u32)sizeof(gs_vertex);
    if (bytes > VBO_BYTES) bytes = VBO_BYTES / sizeof(gs_vertex) * sizeof(gs_vertex);
    if (vbo_off + bytes > VBO_BYTES) { glBufferData(GL_ARRAY_BUFFER, VBO_BYTES, NULL, GL_STREAM_DRAW); vbo_off = 0; }
    glBufferSubData(GL_ARRAY_BUFFER, vbo_off, bytes, v);
    GLint first = (GLint)(vbo_off / sizeof(gs_vertex));
    vbo_off += bytes;
    return first;
}

void gsgl_draw(const gs_draw_state *st, const gs_vertex *v, u32 n, int same, int run) {
    /* same: cur already holds st (only gsgl_draw sets cur, from the state passed) */
    if (have && (nv + n > MAXV || (!same && memcmp(st, &cur, sizeof cur)))) { run_next = run; gsgl_flush(); run_next = 0; }
    if (!have) { cur = *st; have = 1; }
    memcpy(vb + nv, v, n * sizeof *v);
    vrun[nv / 3] = (u8)run; if (n == 6) vrun[nv / 3 + 1] = 0;
    nv += n;
}

/* COLCLAMP = 0 (colour wrap): the blend result is kept mod 256 instead of being
 * clamped. The game's shadow volumes need it: into a 16-bit buffer filled with
 * 0x78 it adds 0x08 for front faces and 0xf8 (-8 mod 256) for back faces, then
 * keeps bit 7 by writing 0 with FBMSK 0x80808080. Partial FBMSK bits (not a
 * whole channel) need the same treatment: such a batch is drawn into a float
 * copy of the target (no clamp), then a resolve pass writes back
 * (new mod 256 or clamped) & ~FBMSK | old & FBMSK. */
static dtex wrap_tex, old_tex; static int wrap_w, wrap_h, old_w, old_h; static u64 n_wrap, n_bitmask;
static GLuint wprog; static GLint wu_dst, wu_src, wu_tex, wu_old, wu_wrap, wu_mask;
/* Present with an area filter: each window pixel averages the source texels it
 * covers (up to 4x4 bilinear taps = 8x8 texels), so a picture rendered at
 * scale 2-4 is properly supersampled instead of reduced by one bilinear tap.
 * When the picture is enlarged it is one bilinear tap, as before. */
static GLuint pprog; static GLint pu_dst, pu_src, pu_tex;
static GLuint sprog; static GLint su_dst, su_src;   /* sharp bilinear */
static GLuint eprog, rprog; static GLint eu_dst, eu_src, ru_dst, ru_src;   /* FSR 1: upscale, sharpen */
static const char *pfs_src =
    "#version 330 core\n"
    "uniform sampler2D u_tex; in vec2 v_uv; out vec4 o;\n"
    "void main() {\n"
    "  vec2 ts = vec2(textureSize(u_tex, 0));\n"
    "  vec2 fp = max(abs(vec2(dFdx(v_uv.x), dFdy(v_uv.y))), abs(vec2(dFdy(v_uv.x), dFdx(v_uv.y)))) * ts;\n"
    "  ivec2 n = ivec2(clamp(ceil(fp / 2.0), vec2(1.0), vec2(8.0)));\n"
    "  vec2 st = fp / ts / vec2(n);\n"
    "  vec2 base = v_uv - 0.5 * fp / ts + 0.5 * st;\n"
    "  if (n == ivec2(1)) base = v_uv;\n"
    "  vec3 acc = vec3(0.0);\n"
    "  for (int y = 0; y < n.y; y++) for (int x = 0; x < n.x; x++) acc += textureLod(u_tex, base + st * vec2(x, y), 0.0).rgb;\n"
    "  o = vec4(acc / float(n.x * n.y), 1.0);\n"
    "}\n";
static const char *sfs_src =   /* Sharp bilinear, as shaders/sharp.frag */
    "#version 330 core\n"
    "uniform sampler2D u_tex; in vec2 v_uv; out vec4 o;\n"
    "void main() {\n"
    "  vec2 ts = vec2(textureSize(u_tex, 0));\n"
    "  vec2 fp = max(abs(vec2(dFdx(v_uv.x), dFdy(v_uv.y))), abs(vec2(dFdy(v_uv.x), dFdx(v_uv.y)))) * ts;\n"
    "  if (max(fp.x, fp.y) > 1.5) {\n"
    "    ivec2 n = ivec2(clamp(ceil(fp / 2.0), vec2(1.0), vec2(8.0)));\n"
    "    vec2 st = fp / ts / vec2(n);\n"
    "    vec2 base = v_uv - 0.5 * fp / ts + 0.5 * st;\n"
    "    if (n == ivec2(1)) base = v_uv;\n"
    "    vec3 acc = vec3(0.0);\n"
    "    for (int y = 0; y < n.y; y++) for (int x = 0; x < n.x; x++) acc += textureLod(u_tex, base + st * vec2(x, y), 0.0).rgb;\n"
    "    o = vec4(acc / float(n.x * n.y), 1.0);\n"
    "    return;\n"
    "  }\n"
    "  vec2 scale = max(floor(1.0 / max(fp, vec2(1e-6)) + 0.01), vec2(1.0));\n"
    "  vec2 t = v_uv * ts, flat_half = 0.5 - 0.5 / scale, d = fract(t) - 0.5;\n"
    "  vec2 f = (d - clamp(d, -flat_half, flat_half)) * scale + 0.5;\n"
    "  o = vec4(texture(u_tex, (floor(t) + f) / ts).rgb, 1.0);\n"
    "}\n";
static const char *wfs_src =
    "#version 330 core\n"
    "uniform sampler2D u_tex, u_old; uniform int u_wrap; uniform uvec4 u_mask; in vec2 v_uv; out vec4 o;\n"
    "uvec4 z2a(float dz, int f, uvec4 m) {\n"   /* Tenchu's depth fog (depth_to_colour): u_tex is the depth buffer */
    "  float zf = dz * 4294967296.0;\n"
    "  uint z = dz <= 0.0 ? 0u : dz >= 1.0 ? 0xffffffffu : zf < 8388608.0 ? uint(zf + 0.5) : uint(zf);\n"
    "  uint W = ~(m.r | (m.g << 8) | (m.b << 16) | (m.a << 24)), w16 = (W >> 16) | (W & 0xffffu), r = 0u;\n"
    "  uint ta0 = uint(f >> 8) & 255u, ta1 = uint(f >> 16) & 255u;\n"
    "  for (int hf = 0; hf < 2; hf++) {\n"
    "    uint h = (z >> uint(16 * ((f & 4) != 0 ? hf ^ 1 : hf))) & 0xffffu;\n"
    "    uint a8 = ((f & 8) != 0 && (h & 0x7fffu) == 0u) ? 0u : (h & 0x8000u) != 0u ? ta1 : ta0;\n"
    "    if ((f & 16) != 0) a8 |= 0x80u;\n"
    "    r |= (((h & 0x7fffu) | ((a8 & 0x80u) != 0u ? 0x8000u : 0u)) & w16) << uint(16 * hf);\n"
    "  }\n"
    "  r &= W;\n"
    "  return uvec4(r & 255u, (r >> 8) & 255u, (r >> 16) & 255u, r >> 24);\n"
    "}\n"
    "void main() {\n"
    "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "  vec4 v = floor(texelFetch(u_tex, p, 0) * 255.0 + 0.5);\n"
    "  v = u_wrap == 1 ? mod(v, 256.0) : clamp(v, 0.0, 255.0);\n"
    "  uvec4 n = (u_wrap & 3) == 2 ? z2a(texelFetch(u_tex, p, 0).r, u_wrap, u_mask) : uvec4(v);\n"
    "  uvec4 d = uvec4(floor(texelFetch(u_old, p, 0) * 255.0 + 0.5));\n"
    "  o = vec4((n & ~u_mask) | (d & u_mask)) / 255.0;\n"
    "}\n";
/* rect = scissor in target pixels (scaled): x, y, w, h */
/* The scratch textures only grow: a larger attachment than the target is fine
 * (same origin, the viewport and scissor stay the target's). */
static int srect_last[4];   /* the scissor of the batch being merged: the resolve writes only there (wrap_begin copied only that) */
static void wrap_begin(target *t, int need_old, const int *rect) {
    int w = t->w * S, h = TH * S;
    memcpy(srect_last, rect, sizeof srect_last);
    if (!wrap_tex || w > wrap_w || h > wrap_h) {
        if (wrap_tex) dev_tex_free(wrap_tex);
        if (w < wrap_w) w = wrap_w;
        if (h < wrap_h) h = wrap_h;
        wrap_tex = dev_tex_new(w, h, DF_RGBA32F); wrap_w = w; wrap_h = h;
    }
    if (need_old) {
        if (!old_tex || w > old_w || h > old_h) {
            int ow = w > old_w ? w : old_w, oh = h > old_h ? h : old_h;
            if (old_tex) dev_tex_free(old_tex);
            old_tex = dev_tex_new(ow, oh, DF_RGBA8); old_w = ow; old_h = oh;
        }
        dev_copy_rect(t->tex, rect[0], rect[1], old_tex, rect[0], rect[1], rect[2], rect[3]);
    }
    dev_copy_rect(t->tex, rect[0], rect[1], wrap_tex, rect[0], rect[1], rect[2], rect[3]);
}
static void wrap_end(target *t, const int *cm, int wrap, u32 mask, int need_old) {
    u32 m4[4] = { need_old ? mask & 0xff : 0, need_old ? (mask >> 8) & 0xff : 0, need_old ? (mask >> 16) & 0xff : 0, need_old ? mask >> 24 : 0 };
    dev_resolve(t->tex, (int)(t->w * S), TH * S, srect_last, cm, wrap_tex, need_old ? old_tex : wrap_tex, wrap, m4);
}

/* ---- depth to colour bits (Tenchu's depth fog) --------------------------------------
 * Tenchu reads its Z buffer as a PSMZ16 texture and draws it 1:1 into a PSMCT16 view of the
 * PSMCT32 frame with a partial FBMSK (0x3fff: the top byte of every 16-bit pixel is written).
 * Z formats differ from colour formats only by the block XOR 24, at 16 and at 32 bits, so the
 * 16-bit pixel at (x, y) and the Z16 texel at (x, y) are the same half of the CT32 pixel and
 * of the Z32 pixel at one position P: the pass copies bits of Z(P) into the colour at P
 * (0x3fff: depth bytes 1 and 3 into green and alpha), and a later pass blends the fog by that
 * destination alpha. Here depth stays on the GPU and the CT16 draw would make a separate
 * target, so the pass is done directly: depth read back, the written bits built per pixel and
 * merged into the CT32 target with the masked resolve. GS_Z2A=0 turns it off. */
static dtex z2a_src, z2a_old; static int z2a_w, z2a_h; static u64 n_z2a; static u64 n_ad_copies;
static u32 ct16_written(u32 m) {   /* FBMSK in RGBA8888 terms -> written bits of a 5551 pixel */
    u32 w = 0;
    for (int k = 0; k < 5; k++) {
        if (!((m >> (3 + k)) & 1)) w |= 1u << k;
        if (!((m >> (11 + k)) & 1)) w |= 1u << (5 + k);
        if (!((m >> (19 + k)) & 1)) w |= 1u << (10 + k);
    }
    if (!(m >> 31)) w |= 0x8000;
    return w;
}
static int depth_to_colour(const gs_draw_state *st, const gs_vertex *vb, u32 n) {
    static int off = -1; if (off < 0) { const char *e = getenv("GS_Z2A"); off = e && *e == '0'; }
    if (off || !st->tme || !n) return 0;
    if (!(st->tpsm == PSMZ32 || st->tpsm == PSMZ24 || st->tpsm == PSMZ16 || st->tpsm == PSMZ16S)) return 0;
    if (st->fpsm != PSMCT16 && st->fpsm != PSMCT16S) return 0;
    static int nlog;
    target *tc = 0; dtex ztex = 0;
    for (int i = 0; i < NT; i++) {
        target *t = &tg[i];
        if (!t->used) continue;
        if (!tc && t->fbp == st->fbp && t->w == st->fbw * 64 && (t->psm == PSMCT32 || t->psm == PSMCT24)) tc = t;
        if (!ztex && t->ztex && t->zbp == st->tbp) ztex = t->ztex;
    }
    if (!tc || !ztex) { if (nlog++ < 5) LOG("gs: depth->colour pass at frame %llu: no CT32 target at %x or no depth at %x\n", (unsigned long long)g_frame, st->fbp, st->tbp); return 0; }
    if (st->tpsm != PSMZ16 || st->fpsm != PSMCT16 || st->tfx != 1) {
        if (nlog++ < 5) LOG("gs: depth->colour pass at frame %llu: tex psm %x frame psm %x tfx %u not handled\n", (unsigned long long)g_frame, st->tpsm, st->fpsm, st->tfx);
        return 0;
    }
    /* The texture lands on the frame with one shift for the whole batch: texel = pixel + (du, 0)
       (UV at texel centres, +0.5). du 0: each 16-bit half gets the same half of the depth word.
       du -8 (Tenchu: 8-pixel strips at x 8-16, 24-32, ...): CT16 pixels 8 apart are the two halves of
       one 32-bit word, so the high halves get the low halves of depth; du +8 the other way. */
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    float du = 0; int bad = 0;
    for (u32 i = 0; i < n; i++) {
        float u = vb[i].s - 0.5f, v = vb[i].t - 0.5f;
        if (!st->fst) { bad = 1; break; }
        float a = u - vb[i].x, b = v - vb[i].y;
        if (i == 0) du = a;
        if (fabsf(a - du) > 0.25f || fabsf(b) > 0.25f) bad = 1;
        if (vb[i].x < x0) x0 = vb[i].x; if (vb[i].x > x1) x1 = vb[i].x;
        if (vb[i].y < y0) y0 = vb[i].y; if (vb[i].y > y1) y1 = vb[i].y;
    }
    int idu = (int)lrintf(du);
    if (bad || !(idu == 0 || idu == -8 || idu == 8)) {
        if (nlog++ < 5) {
            LOG("gs: depth->colour pass at frame %llu: texel offset not handled (du %.2f), %u verts fst %u:\n", (unsigned long long)g_frame, du, n, st->fst);
            for (u32 k = 0; k < n && k < 12; k++) LOG("   v%u %.2f,%.2f stq %g,%g,%g\n", k, vb[k].x, vb[k].y, vb[k].s, vb[k].t, vb[k].q);
        }
        return 0;
    }
    if (x0 < (float)st->scx0) x0 = (float)st->scx0; if (x1 > (float)st->scx1 + 1) x1 = (float)st->scx1 + 1;
    if (y0 < (float)st->scy0) y0 = (float)st->scy0; if (y1 > (float)st->scy1 + 1) y1 = (float)st->scy1 + 1;
    /* the whole width (strips may start at 8) and whole page rows: CT16 pages are 64 rows, CT32 32 */
    if (x1 - x0 < (float)(st->fbw * 64) - 16.5f) {
        if (nlog++ < 5) LOG("gs: depth->colour pass at frame %llu: covers x %.1f-%.1f, not the full width\n", (unsigned long long)g_frame, x0, x1);
        return 0;
    }
    u32 p0 = (u32)(y0 + 0.5f) / 64, p1 = ((u32)(y1 + 0.5f) + 63) / 64;
    u32 r0 = p0 * 32, r1 = p1 * 32;
    if (r1 > tc->hmax) r1 = tc->hmax;
    if (r1 <= r0) return 0;
    u32 w16 = ct16_written(st->fbmsk);
    u32 W = idu == 0 ? (w16 | w16 << 16) : idu < 0 ? w16 << 16 : w16;   /* the halves this batch writes */
    int swap = idu != 0;
    if (nlog++ < 3) LOG("gs: depth->colour pass at frame %llu: fb %x rows %u-%u, z %x, du %d, FBMSK %08x -> bits %08x, TEXA %x/%x aem %u fba %u, ZBUF psm %x\n",
                        (unsigned long long)g_frame, st->fbp, r0, r1, st->tbp, idu, st->fbmsk, W, st->ta0, st->ta1, st->aem, st->fba, st->zpsm);
    int iw = (int)(tc->w * S), ih = (int)((r1 - r0) * S), iy = (int)(r0 * S);
    int tw = iw, th = TH * S;
    u32 keep = ~W;
    u32 m4[4] = { keep & 0xff, (keep >> 8) & 0xff, (keep >> 16) & 0xff, keep >> 24 };
    int sc[4] = { 0, iy, iw, ih }, cm[4] = { 1, 1, 1, 1 };
    /* On the GPU: the resolve shader reads the depth buffer itself (mode 2, wfs_src z2a / gs_resolve.frag).
       The CPU path below read the whole depth buffer back every frame and waited for it: 16x the work at 8x
       as at 2x, and sound underruns at 7x-8x (hand test, 2026-12-14). GS_Z2A_CPU=1: the CPU path (and Z2A_DUMP). */
    static int cpu = -1; if (cpu < 0) { const char *e = getenv("GS_Z2A_CPU"); cpu = e && *e == '1'; }
    if (!cpu) {
        if (!z2a_old || tw > z2a_w || th > z2a_h) {
            if (z2a_src) dev_tex_free(z2a_src);
            if (z2a_old) dev_tex_free(z2a_old);
            z2a_w = tw > z2a_w ? tw : z2a_w; z2a_h = th > z2a_h ? th : z2a_h;
            z2a_src = 0; z2a_old = dev_tex_new(z2a_w, z2a_h, DF_RGBA8);
        }
        int flags = 2 | (swap ? 4 : 0) | (st->aem ? 8 : 0) | (st->fba ? 16 : 0) | (int)(st->ta0 & 255) << 8 | (int)(st->ta1 & 255) << 16;
        dev_copy_rect(tc->tex, 0, iy, z2a_old, 0, iy, iw, ih);
        dev_resolve(tc->tex, iw, th, sc, cm, ztex, z2a_old, flags, m4);
        tc->dirty = 1; tc->clean = 0;
        n_z2a++;
        return 1;
    }
    float *d = malloc((size_t)iw * ih * sizeof(float)); u32 *pix = malloc((size_t)iw * ih * 4);
    if (!d || !pix) { free(d); free(pix); return 0; }
    dev_read_depth(tc->tex, ztex, 0, iy, iw, ih, d);
    for (int k = 0; k < iw * ih; k++) {
        double zv = (double)d[k] * 4294967296.0;
        u32 z = zv <= 0 ? 0 : zv >= 4294967295.0 ? 0xffffffffu : (u32)(zv + 0.5);
        u32 out = 0;
        for (int half = 0; half < 2; half++) {
            u32 h = (z >> (16 * (swap ? half ^ 1 : half))) & 0xffff;   /* the texel this half of the frame gets */
            u32 a8 = (st->aem && !(h & 0x7fff)) ? 0 : (h & 0x8000) ? st->ta1 : st->ta0;
            if (st->fba) a8 |= 0x80;
            u32 o = (h & 0x7fff) | ((a8 & 0x80) ? 0x8000u : 0);
            out |= (o & w16) << (16 * half);
        }
        out &= W;
        pix[k] = out;   /* the CT32 word: R in the low byte, as the target stores it */
    }
    {   /* Z2A_DUMP=<frame> (diagnostic): the alpha this pass writes, as z2a_<frame>.pgm */
        static long dump = -2; if (dump == -2) { const char *e = getenv("Z2A_DUMP"); dump = e ? atol(e) : -1; }
        if (dump >= 0 && (long)g_frame == dump) {
            char nm[64]; snprintf(nm, sizeof nm, "z2a_%llu.pgm", (unsigned long long)g_frame);
            FILE *f = fopen(nm, "wb");
            if (f) { fprintf(f, "P5\n%d %d\n255\n", iw, ih); for (int k = 0; k < iw * ih; k++) fputc((int)(pix[k] >> 24) * 2 > 255 ? 255 : (int)(pix[k] >> 24) * 2, f); fclose(f); }
        }
    }
    if (!z2a_src || tw > z2a_w || th > z2a_h) {
        if (z2a_src) dev_tex_free(z2a_src);
        if (z2a_old) dev_tex_free(z2a_old);
        z2a_w = tw > z2a_w ? tw : z2a_w; z2a_h = th > z2a_h ? th : z2a_h;
        z2a_src = dev_tex_new(z2a_w, z2a_h, DF_RGBA8); z2a_old = dev_tex_new(z2a_w, z2a_h, DF_RGBA8);
    }
    dev_tex_upload(z2a_src, 0, iy, iw, ih, pix);
    dev_copy_rect(tc->tex, 0, iy, z2a_old, 0, iy, iw, ih);
    dev_resolve(tc->tex, iw, th, sc, cm, z2a_src, z2a_old, 0, m4);
    tc->dirty = 1; tc->clean = 0;
    free(d); free(pix);
    n_z2a++;
    return 1;
}

/* ---- GL device (gsdev.h) ---------------------------------------------------------
 * Everything below the GS logic asks of OpenGL. A dtex is a GL texture name;
 * framebuffers are made per (colour, depth) pair as needed and dropped with
 * their textures. */
static struct { GLuint fbo, c, z; } fbt[64]; static int nfbt;
static GLuint fbo_for(GLuint c, GLuint z) {
    for (int i = 0; i < nfbt; i++) if (fbt[i].c == c && fbt[i].z == z) return fbt[i].fbo;
    if (nfbt == 64) { glDeleteFramebuffers(1, &fbt[0].fbo); memmove(fbt, fbt + 1, 63 * sizeof fbt[0]); nfbt = 63; }
    GLuint f; glGenFramebuffers(1, &f); glBindFramebuffer(GL_FRAMEBUFFER, f);
    if (c) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c, 0);
    if (z) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, z, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) LOG("gs: framebuffer incomplete (colour %u, depth %u)\n", c, z);
    fbt[nfbt].fbo = f; fbt[nfbt].c = c; fbt[nfbt].z = z; nfbt++;
    return f;
}
static void fbo_forget(GLuint t) {
    for (int i = 0; i < nfbt; ) if (fbt[i].c == t || fbt[i].z == t) { glDeleteFramebuffers(1, &fbt[i].fbo); fbt[i] = fbt[--nfbt]; } else i++;
}
static dtex gl_dev_tex_new(int w, int h, int fmt) {
    if (fmt == DF_D32F) return new_tex(w, h, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT);
    if (fmt == DF_RGBA32F) return new_tex(w, h, GL_RGBA32F, GL_RGBA, GL_FLOAT);
    return new_tex(w, h, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);
}
static void gl_dev_tex_free(dtex t) { if (!t) return; fbo_forget(t); cglDeleteTextures(1, &t); }
static void gl_errors_clear(void) { for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++) {} }   /* a lost context never runs out */
static dtex gl_dev_tex_new_mips(int w, int h, int levels) {
    gl_errors_clear();   /* only this allocation's errors below */
    GLuint t = new_tex(w, h, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE);   /* bound */
    for (int l = 1; l < levels; l++) glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA8, w >> l, h >> l, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    if (glGetError() != GL_NO_ERROR) { cglDeleteTextures(1, &t); return 0; }   /* out of memory: no half texture */
    glTexParameteri(GL_TEXTURE_2D, 0x813D /* GL_TEXTURE_MAX_LEVEL */, levels - 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);   /* texelFetch of a level wants them all */
    return t;
}
static int gl_dev_tex_upload_level(dtex t, int level, int w, int y, int rows, const u32 *pix) {
    gl_errors_clear();
    cglBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, level, 0, y, w, rows, GL_RGBA, GL_UNSIGNED_BYTE, pix);
    return glGetError() == GL_NO_ERROR;
}
static void gl_dev_tex_upload(dtex t, int x, int y, int w, int h, const u32 *pix) {
    cglBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pix);
}
static void gl_dev_clear_color(dtex t, float r, float g, float b, float a) {
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(t, 0));
    cglDisable(GL_SCISSOR_TEST); cglColorMask(1, 1, 1, 1);
    glClearColor(r, g, b, a); glClear(GL_COLOR_BUFFER_BIT);
}
static void gl_dev_clear_depth(dtex c, dtex z, float v) {
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(c, z));
    cglDisable(GL_SCISSOR_TEST);
    cglDepthMask(1); glClearDepth(v); glClear(GL_DEPTH_BUFFER_BIT);
}
static void gl_dev_put_rgba(dtex t, int tw, int th, int dx, int dy, int dw, int dh, const u32 *pix, int w, int h) {
    stage_ensure(w, h);
    cglBindTexture(GL_TEXTURE_2D, stage_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pix);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(t, 0)); glViewport(0, 0, tw, th);
    cglDisable(GL_BLEND); cglDisable(GL_DEPTH_TEST); cglDisable(GL_SCISSOR_TEST);
    cglColorMask(1, 1, 1, 1);
    cglUseProgram(cprog);
    glUniform4f(cu_dst, (float)dx / tw * 2 - 1, (float)dy / th * 2 - 1, (float)(dx + dw) / tw * 2 - 1, (float)(dy + dh) / th * 2 - 1);
    glUniform4f(cu_src, 0, 0, (float)w / stage_w, (float)h / stage_h);
    glUniform1i(cu_alpha1, 0);
    cglActiveTexture(GL_TEXTURE0);
    cglBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
static void gl_dev_copy_rect(dtex src, int sx, int sy, dtex dst, int dx, int dy, int w, int h) {
    /* both looked up first: fbo_for binds GL_FRAMEBUFFER (read and draw) when it makes a new one */
    fbo_for(src, 0);
    GLuint df = fbo_for(dst, 0);
    GLuint rf = fbo_for(src, 0);   /* again: making dst's may have evicted src's (cache full, src the oldest) */
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rf);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, df);
    cglDisable(GL_SCISSOR_TEST); cglColorMask(1, 1, 1, 1);
    glBlitFramebuffer(sx, sy, sx + w, sy + h, dx, dy, dx + w, dy + h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
}
static void read_down(dtex t, int s, int x0, int y0, int w, int h, int exact, u32 *out) {
    if (s > 1 && exact) {
        /* The GS samples a pixel at its integer coordinate, which is the centre of
         * the top-left sub-pixel here. The blit below takes a middle sub-pixel
         * instead: fine for pictures, wrong at primitive edges for data. */
        u32 *full = malloc((size_t)w * s * h * s * 4);
        if (full) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(t, 0));
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(x0 * s, y0 * s, w * s, h * s, GL_RGBA, GL_UNSIGNED_BYTE, full);
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) out[(size_t)y * w + x] = full[(size_t)y * s * w * s + x * s];
            free(full);
            return;
        }
    }
    if (s == 1) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(t, 0));
    } else {
        rd_ensure(w, h);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(t, 0));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rd_fbo);
        cglDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(x0 * s, y0 * s, (x0 + w) * s, (y0 + h) * s, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, rd_fbo);
        x0 = 0; y0 = 0;
    }
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(x0, y0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
}
static void gl_dev_read_down(dtex t, int s, int x, int y, int w, int h, int exact, u32 *out) { read_down(t, s, x, y, w, h, exact, out); }
static struct { void *owner; int k; GLuint pbo; u32 bytes; int full; } apb[64];
static int apb_find(void *owner, int k, int make) {
    for (int i = 0; i < 64; i++) if (apb[i].owner == owner && apb[i].k == k) return i;
    if (!make) return -1;
    for (int i = 0; i < 64; i++) if (!apb[i].owner) { apb[i].owner = owner; apb[i].k = k; apb[i].pbo = 0; apb[i].bytes = 0; apb[i].full = 0; return i; }
    return -1;
}
static void gl_dev_read_down_async(dtex t, int s, int x, int y, int w, int h, void *owner, int k) {
    int i = apb_find(owner, k, 1); if (i < 0) return;
    u32 bytes = (u32)w * h * 4;
    if (!apb[i].pbo) glGenBuffers(1, &apb[i].pbo);
    cglBindBuffer(GL_PIXEL_PACK_BUFFER, apb[i].pbo);
    if (apb[i].bytes < bytes) { glBufferData(GL_PIXEL_PACK_BUFFER, bytes, NULL, GL_STREAM_READ); apb[i].bytes = bytes; }
    read_down(t, s, x, y, w, h, 0, (u32 *)0);
    cglBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    apb[i].full = 1;
}
static const u32 *gl_dev_async_map(void *owner, int k) {
    int i = apb_find(owner, k, 0); if (i < 0 || !apb[i].full) return NULL;
    cglBindBuffer(GL_PIXEL_PACK_BUFFER, apb[i].pbo);
    const u32 *p = glMapBuffer(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY);
    if (!p) cglBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    return p;
}
static void gl_dev_async_unmap(void *owner, int k) {
    int i = apb_find(owner, k, 0); if (i < 0) return;
    cglBindBuffer(GL_PIXEL_PACK_BUFFER, apb[i].pbo);
    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    cglBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}
static void gl_dev_async_free(void *owner) {
    for (int i = 0; i < 64; i++) if (apb[i].owner == owner) { if (apb[i].pbo) glDeleteBuffers(1, &apb[i].pbo); memset(&apb[i], 0, sizeof apb[i]); }
}
static void gl_dev_read_depth(dtex c, dtex z, int x, int y, int w, int h, float *out) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(c, z));
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(x, y, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, out);
}
static void gl_dev_resolve(dtex dst, int vw, int vh, const int *sc, const int *cm, dtex src, dtex old, int wrap, const u32 *mask4) {
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(dst, 0)); glViewport(0, 0, vw, vh);
    cglDisable(GL_BLEND); cglDisable(GL_DEPTH_TEST);
    cglEnable(GL_SCISSOR_TEST); cglScissor(sc[0], sc[1], sc[2], sc[3]);   /* as the batch: it was already set so */
    cglColorMask(cm[0], cm[1], cm[2], cm[3]);
    cglUseProgram(wprog);
    glUniform4f(wu_dst, -1, -1, 1, 1); glUniform4f(wu_src, 0, 0, 1, 1);
    glUniform1i(wu_wrap, wrap);
    glUniform4ui(wu_mask, mask4[0], mask4[1], mask4[2], mask4[3]);
    cglActiveTexture(GL_TEXTURE0 + 1); cglBindTexture(GL_TEXTURE_2D, old);
    cglActiveTexture(GL_TEXTURE0); cglBindTexture(GL_TEXTURE_2D, src);
    cglBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
static GLenum zfunc(u32 t);
static void gl_dev_draw_batch(const dev_batch *b, const gs_vertex *v, u32 n) {
    const dev_uniforms *u = &b->u;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_for(b->color, b->depth)); glViewport(0, 0, b->vw, b->vh);
    if (b->ztest) { cglEnable(GL_DEPTH_TEST); cglDepthFunc(zfunc((u32)(b->ztest - 1))); cglDepthMask((GLboolean)b->zwrite); }
    else cglDisable(GL_DEPTH_TEST);
    cglEnable(GL_SCISSOR_TEST);
    cglScissor(b->scissor[0], b->scissor[1], b->scissor[2], b->scissor[3]);
    cglColorMask((GLboolean)b->cm[0], (GLboolean)b->cm[1], (GLboolean)b->cm[2], (GLboolean)b->cm[3]);
    cglUseProgram(prog);
    U2f(U.rtsize, u->rtsize[0], u->rtsize[1]);
    U1f(U.half, u->half);
    U1f(U.yoff, u->yoff);
    U1i(U.tme, u->tme);
    U1i(U.mxl, u->mxl); U1i(U.mmin, u->mmin);   /* always: 8 is a texture pack's picture, also one with a single level */
    if (u->mxl) {
        U1i(U.lcm, u->lcm); U1i(U.mipl, u->mipl); U1f(U.mipk, u->mipk);
        for (int k = 1; k <= u->mxl; k++) { cglActiveTexture(GL_TEXTURE0 + k); cglBindTexture(GL_TEXTURE_2D, b->tex[k]); }
    }
    cglActiveTexture(GL_TEXTURE0);
    cglBindTexture(GL_TEXTURE_2D, b->tex[0]);
    if (u->tme) {
        U1i(U.fst, u->fst); U1i(U.tfx, u->tfx); U1i(U.tcc, u->tcc);
        U1i(U.linear, u->linear);
        U1i(U.rt24, u->rt24); U1i(U.aem, u->aem); U1f(U.ta0, u->ta0);
        U2f(U.tsize, u->tsize[0], u->tsize[1]);
        U4f(U.tmap, u->tmap[0], u->tmap[1], u->tmap[2], u->tmap[3]);
        U2i(U.wrap, u->wrap[0], u->wrap[1]);
        U4i(U.region, u->region[0], u->region[1], u->region[2], u->region[3]);
    }
    U1i(U.atst, u->atst); U1i(U.aref, u->aref);
    U1i(U.fge, u->fge);
    U3f(U.fogcol, u->fogcol[0], u->fogcol[1], u->fogcol[2]);
    U1i(U.fba, u->fba);
    U1i(U.snap, u->snap);
    U1i(U.pabe, u->pabe);   /* PABE, and DATE/DATM in bits 1-2: DATE is read with or without blending */
    U1i(U.dstread, b->dst != 0);
    if (b->dst) { cglActiveTexture(GL_TEXTURE0 + 7); cglBindTexture(GL_TEXTURE_2D, b->dst); cglActiveTexture(GL_TEXTURE0); }
    if (b->blend) {
        U1i(U.abe, 1);
        U1i(U.csel, u->csel);
        U4i(U.abd, u->abd[0], u->abd[1], u->abd[2], u->abd[3]);
        U2i(U.sgn, u->sgn[0], u->sgn[1]);
        U1f(U.fix, u->fix);
        cglEnable(GL_BLEND);
        cglBlendEquationSeparate(b->blend_eq == 2 ? GL_FUNC_REVERSE_SUBTRACT : b->blend_eq == 1 ? GL_FUNC_SUBTRACT : GL_FUNC_ADD, GL_FUNC_ADD);
        cglBlendFuncSeparate(GL_ONE, GL_SRC1_COLOR, GL_ONE, GL_ZERO);
    } else {
        U1i(U.abe, 0);
        cglDisable(GL_BLEND);
    }
    cglBindVertexArray(vao);
    cglBindBuffer(GL_ARRAY_BUFFER, vbo);
    GLint first = vbo_put(v, n);
    GLenum mode = b->lines ? GL_LINES : GL_TRIANGLES;
    if (b->pass0) {
        U1i(U.afail_pass, 0);
        glDrawArrays(mode, first, n);
    }
    if (b->pass1) {
        U1i(U.afail_pass, 1);
        switch (b->afail) {
        case 1: cglColorMask((GLboolean)b->cm[0], (GLboolean)b->cm[1], (GLboolean)b->cm[2], (GLboolean)b->cm[3]); cglDepthMask(0); break;   /* FB_ONLY */
        case 2: cglColorMask(0, 0, 0, 0); break;                                                                                             /* ZB_ONLY */
        case 3: cglColorMask((GLboolean)b->cm[0], (GLboolean)b->cm[1], (GLboolean)b->cm[2], 0); cglDepthMask(0); break;                      /* RGB_ONLY */
        }
        glDrawArrays(mode, first, n);
    }
}

/* The driver builds its own version of the draw shader for each blend on/off, colour mask and depth use, at the first
 * draw with it: 0.23 to 0.34 s each (AMD, first run after an install; stored by the driver after that), which stopped
 * the game and its sound. One small triangle with each, before the game starts. The states are those of mission 1. */
static void gl_warm_up(void) {
    static const struct { u8 wide, blend, depth, mask; } st[] = {   /* wide: the colour-wrap pass's float target; mask r 1 g 2 b 4 a 8 */
        { 0, 0, 0, 15 }, { 0, 0, 1, 15 }, { 0, 1, 0, 15 }, { 0, 1, 1, 15 }, { 0, 0, 0, 7 }, { 0, 0, 1, 7 }, { 0, 1, 0, 7 }, { 0, 1, 1, 7 },
        { 0, 0, 0, 14 }, { 0, 0, 1, 0 }, { 1, 0, 0, 15 }, { 1, 0, 1, 15 }, { 1, 1, 0, 15 }, { 1, 1, 1, 15 }, { 1, 0, 0, 14 },
    };
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&fq);
    dtex c = gl_dev_tex_new(64, 64, DF_RGBA8), w = gl_dev_tex_new(64, 64, DF_RGBA32F), z = gl_dev_tex_new(64, 64, DF_D32F);
    gs_vertex v[3] = { { 0 } }; v[1].x = 32; v[2].y = 32;
    for (int k = 0; k < (int)(sizeof st / sizeof st[0]); k++) {
        dev_batch b = { 0 };
        b.color = st[k].wide ? w : c; b.depth = st[k].depth ? z : 0; b.vw = b.vh = 64; b.scissor[2] = b.scissor[3] = 64;
        b.ztest = st[k].depth ? 2 : 0;   /* 2: ALWAYS; writing depth or not is the same version */
        for (int i = 0; i < 4; i++) b.cm[i] = st[k].mask >> i & 1;
        b.blend = st[k].blend; b.pass0 = 1; b.u.atst = 1; b.u.rtsize[0] = b.u.rtsize[1] = 64;
        gl_dev_draw_batch(&b, v, 3);
        glFinish(); gsgl_pump();   /* up to 5 s in all: Windows must not call the window dead */
    }
    static const int all[4] = { 0, 0, 64, 64 }, cm[3][4] = { { 1, 1, 1, 1 }, { 1, 1, 1, 0 }, { 0, 1, 1, 1 } }; static const u32 none[4];
    for (int k = 0; wprog && k < 3; k++) gl_dev_resolve(c, 64, 64, all, cm[k], w, w, 0, none);
    glFinish();
    gl_dev_tex_free(c); gl_dev_tex_free(w); gl_dev_tex_free(z);
    QueryPerformanceCounter(&t1);
    LOG("gs: OpenGL shader versions ready in %.0f ms\n", (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart);
}

/* dispatch: Vulkan draws when GS_RENDERER=vulkan made its device (gs_vk.c), else OpenGL */
extern int g_vkdev;
dtex vkd_tex_new(int, int, int); void vkd_tex_free(dtex); void vkd_tex_upload(dtex, int, int, int, int, const u32 *);
void vkd_clear_color(dtex, float, float, float, float); void vkd_clear_depth(dtex, dtex, float);
void vkd_put_rgba(dtex, int, int, int, int, int, int, const u32 *, int, int); void vkd_copy_rect(dtex, int, int, dtex, int, int, int, int);
void vkd_read_down(dtex, int, int, int, int, int, int, u32 *); void vkd_read_down_async(dtex, int, int, int, int, int, void *, int);
const u32 *vkd_async_map(void *, int); void vkd_async_unmap(void *, int); void vkd_async_free(void *);
void vkd_read_depth(dtex, dtex, int, int, int, int, float *); void vkd_resolve(dtex, int, int, const int *, const int *, dtex, dtex, int, const u32 *);
void vkd_draw_batch(const dev_batch *, const gs_vertex *, u32);
int vkd_init(void); void vkd_end_frame(void);
void vkd_present(dtex src, float u0, float v0, float u1, float v1, int cw, int ch, int vx, int vy, int vw, int vh, int filter, int repeat, dtex menu, const float *mrect);
dtex dev_tex_new(int w, int h, int f) { return g_vkdev ? vkd_tex_new(w, h, f) : gl_dev_tex_new(w, h, f); }
dtex vkd_tex_new_mips(int, int, int); int vkd_tex_upload_level(dtex, int, int, int, int, const u32 *);
size_t vkd_tex_need(int, int, int); size_t vkd_tex_retiring(void);
dtex dev_tex_new_mips(int w, int h, int levels) { return g_vkdev ? vkd_tex_new_mips(w, h, levels) : gl_dev_tex_new_mips(w, h, levels); }
size_t dev_tex_need(int w, int h, int levels) { return g_vkdev ? vkd_tex_need(w, h, levels) : 0; }
size_t dev_tex_retiring(void) { return g_vkdev ? vkd_tex_retiring() : 0; }
int dev_tex_upload_level(dtex t, int l, int w, int y, int rows, const u32 *p) { return g_vkdev ? vkd_tex_upload_level(t, l, w, y, rows, p) : gl_dev_tex_upload_level(t, l, w, y, rows, p); }
void dev_tex_free(dtex t) { if (g_vkdev) vkd_tex_free(t); else gl_dev_tex_free(t); }
void dev_tex_upload(dtex t, int x, int y, int w, int h, const u32 *p) { if (g_vkdev) vkd_tex_upload(t, x, y, w, h, p); else gl_dev_tex_upload(t, x, y, w, h, p); }
void dev_clear_color(dtex t, float r, float g, float b, float a) { if (g_vkdev) vkd_clear_color(t, r, g, b, a); else gl_dev_clear_color(t, r, g, b, a); }
void dev_clear_depth(dtex c, dtex z, float v) { if (g_vkdev) vkd_clear_depth(c, z, v); else gl_dev_clear_depth(c, z, v); }
void dev_put_rgba(dtex t, int tw, int th, int dx, int dy, int dw, int dh, const u32 *pix, int w, int h) {
    if (g_vkdev) vkd_put_rgba(t, tw, th, dx, dy, dw, dh, pix, w, h); else gl_dev_put_rgba(t, tw, th, dx, dy, dw, dh, pix, w, h);
}
void dev_copy_rect(dtex a, int sx, int sy, dtex b, int dx, int dy, int w, int h) { if (g_vkdev) vkd_copy_rect(a, sx, sy, b, dx, dy, w, h); else gl_dev_copy_rect(a, sx, sy, b, dx, dy, w, h); }
void dev_read_down(dtex t, int sc, int x, int y, int w, int h, int ex, u32 *o) { if (g_vkdev) vkd_read_down(t, sc, x, y, w, h, ex, o); else gl_dev_read_down(t, sc, x, y, w, h, ex, o); }
void dev_read_down_async(dtex t, int sc, int x, int y, int w, int h, void *ow, int k) { if (g_vkdev) vkd_read_down_async(t, sc, x, y, w, h, ow, k); else gl_dev_read_down_async(t, sc, x, y, w, h, ow, k); }
const u32 *dev_async_map(void *ow, int k) { return g_vkdev ? vkd_async_map(ow, k) : gl_dev_async_map(ow, k); }
void dev_async_unmap(void *ow, int k) { if (g_vkdev) vkd_async_unmap(ow, k); else gl_dev_async_unmap(ow, k); }
void dev_async_free(void *ow) { if (g_vkdev) vkd_async_free(ow); else gl_dev_async_free(ow); }
void dev_read_depth(dtex c, dtex z, int x, int y, int w, int h, float *o) { if (g_vkdev) vkd_read_depth(c, z, x, y, w, h, o); else gl_dev_read_depth(c, z, x, y, w, h, o); }
void dev_resolve(dtex d, int vw, int vh, const int *sc, const int *cm, dtex a, dtex o, int wr, const u32 *m) { if (g_vkdev) vkd_resolve(d, vw, vh, sc, cm, a, o, wr, m); else gl_dev_resolve(d, vw, vh, sc, cm, a, o, wr, m); }
void dev_draw_batch(const dev_batch *b, const gs_vertex *v, u32 n) { if (g_vkdev) vkd_draw_batch(b, v, n); else gl_dev_draw_batch(b, v, n); }

static GLenum zfunc(u32 t) { static const GLenum f[4] = { GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER }; return f[t & 3]; }

static u64 ft_tex, ft_state, ft_draw, n_selfcopy, ft_present, ft_from_cyc; static u64 ft_from = ~0ull;
static void gsgl_flush_(void);
void gsgl_flush(void) {
    u64 _c = __rdtsc(); gsgl_flush_(); g_tw[5] += __rdtsc() - _c;
}
/* Wide pictures (16:9, 21:9, 32:9): the 3D view is drawn narrower for the wider picture (main.c ws_sync), the
 * 2D drawing (HUD, the game's pause text) is not and would be stretched with the frame. So it is squeezed towards
 * the middle by what the picture is wider than 4:3, and keeps its shape there. Only while the picture is wide
 * (ws_active: the 3D view is up); the title, menus and story pages are shown at 4:3.
 * 2D is: flat (Q = 1 everywhere), no depth test or one depth for the whole batch, into a buffer as wide as the
 * screen. Left as they are: full-width pieces (backgrounds, fades), untextured full-height strips (screen clears)
 * and copies of render targets. From the WRC runtime (squeeze_hud). */
static u32 shown_w = 512, shown_h = 224;   /* present_rect_ */
/* the picture's shape for a whole frame: read from the EE side once per present (gsgl_present_rect), so the
   HUD of a frame and the picture it is shown in agree when the shape changes (Codex) */
static int frame_ws = -1;
static int frame_shape(void) { int ws_active(void); return frame_ws < 0 ? ws_active() : frame_ws; }
static float hud_factor(void) {
    void ws_aspect(int, int *, int *);
    int mode = frame_shape();
    if (g_cfg.stretch || mode == WS_OFF) return 1.0f;
    int an, ad; ws_aspect(mode, &an, &ad);
    return (4.0f * ad) / (3.0f * an);
}
/* Tenchu's water ripple: the screen copied to 128 x 112 as lines, one under the other, each moved 0-16 of 512 pixels by
   chance. Drawn as they are, S times sharper than a PS2, that is a zigzag, and a wide screen stretches it further. */
static int water_rows(const gs_draw_state *st, const gs_vertex *v, u32 n, float tmap, float tsize) {
    if (S < 2 || tmap <= 1.0f || !st->fst || st->ztst != 1 || n < 32 || (n & 1) || v[0].x != 0 || v[1].x < 1 || v[1].x * 2 > tsize) return 0;
    for (u32 i = 0; i < n; i += 2)
        if (v[i].x != v[0].x || v[i + 1].x != v[1].x || v[i].y != v[0].y + (float)(i / 2) || v[i + 1].y != v[i].y ||
            fabsf(v[i].s) > 32.0f || fabsf(v[i + 1].s - tsize) > 40.0f) return 0;   /* each row: the picture's whole width */
    return 1;
}
/* The rows become one surface: a curve through them (quadratic B-spline, a row's value at its middle) in S steps a row,
   and the shift keeps the width it has on a 4:3 picture. 6 * S vertices a row: n * 3 * S <= MAXV * 3 */
static u32 water_quads(gs_vertex *q, const gs_vertex *v, u32 n, float tsize) {
    float k = hud_factor(); u32 rows = n / 2, m = 0;
    if (n * (u32)S > MAXV) rows = MAXV / (2 * (u32)S);
    float lines = roundf((v[n - 2].t - v[0].t) / (float)(n / 2 - 1));   /* of the picture a row: 2 */
    gs_vertex e[2] = { v[0], v[1] };
    for (u32 i = 0; i <= rows * (u32)S; i++) {
        u32 r = i / (u32)S, r0, r2; float f = (float)(i % (u32)S) / (float)S;
        if (r >= rows) { r = rows - 1; f = 1.0f; }
        r0 = r ? r - 1 : 0; r2 = r + 1 < rows ? r + 1 : r;
        float w0 = 0.5f * (1 - f) * (1 - f), w2 = 0.5f * f * f, w1 = 1 - w0 - w2;
        gs_vertex g[2];
        for (int s = 0; s < 2; s++) {
            const gs_vertex *a = v + r0 * 2 + s, *b = v + r * 2 + s, *c = v + r2 * 2 + s;
            float still = s ? tsize : 0.0f;
            g[s] = *b; g[s].y = b->y + f;
            g[s].s = still + (w0 * a->s + w1 * b->s + w2 * c->s - still) * k;
            still = (g[s].y - v[0].y) * lines;
            g[s].t = still + (w0 * a->t + w1 * b->t + w2 * c->t - still) * k;
        }
        if (i) { q[m++] = e[0]; q[m++] = e[1]; q[m++] = g[0]; q[m++] = e[1]; q[m++] = g[1]; q[m++] = g[0]; }
        e[0] = g[0]; e[1] = g[1];
    }
    return m;
}
/* how a batch is cut must not hang on timing: scene_sprites asks what follows the last pair */
void gsgl_flush_idle(void) { if (!(have && cur.prim == 2 && nv && (vrun[nv / 3 - 1] & 3) == 2)) gsgl_flush(); }
/* Flames, glows and the other sprites in the 3D scene: flat squares too, but depth tested behind the HUD's depth
 * (0x00ffxxxx). The game puts their middle in the right place and sizes them for 4:3: each keeps its middle and
 * gets narrower. As HUD, a flame alone in its batch was pulled off its candle towards the middle of the screen.
 * Depth 1 is the sky, already drawn for the wide view. By look, not by proof: a strip of four corners with one
 * depth (6 vertices here, vrun 1 and 2). v is vb. 1 = a scene batch, not HUD. */
static int scene_sprites(const gs_draw_state *st, gs_vertex *v, u32 n, float k) {
    const float hud_z = 0x00ff0000 / 4294967296.0f, sky_z = 1.5f / 4294967296.0f;
    int scene = 0;
    if (st->prim != 2 || !st->tme || !st->fst || st->ztst == 1) return 0;
    for (u32 i = 0; i + 3 <= n; ) {
        gs_vertex *q = v + i; int quad = i + 6 <= n && q[0].z > sky_z && q[0].z < hud_z;
        if (q[0].z < hud_z) scene = 1;
        for (int j = 1; quad && j < 6; j++) if (q[j].z != q[0].z) quad = 0;
        if (quad && (q[3].x != q[1].x || q[3].y != q[1].y || q[4].x != q[2].x || q[4].y != q[2].y)) quad = 0;   /* XYOFFSET moved inside it */
        /* a whole strip of four corners, not a part of a longer ribbon */
        u32 t = i / 3;
        if (!quad || (vrun[t] & 3) != 1 || vrun[t + 1] != vrun[t] + 1 || (i + 9 <= n ? vrun[t + 2] : run_next) == vrun[t] + 2) { i += 3; continue; }
        float cx = 0.25f * (q[0].x + q[1].x + q[2].x + q[5].x);
        for (int j = 0; j < 6; j++) q[j].x = cx + (q[j].x - cx) * k;
        i += 6;
    }
    return scene;
}
/* 1 = something was made narrower */
static int squeeze_hud(gs_draw_state *st, gs_vertex *v, u32 n, u32 width, float k) {
    if ((st->prim != 1 && st->prim != 2) || width != (shown_w + 63) / 64 * 64) return 0;   /* Tenchu shows 510 of its 512 */
    if (scene_sprites(st, v, n, k)) return 0;
    /* perspective: a 3D batch. Without a texture and without a depth test q is left over */
    if (st->tme || st->ztst != 1) for (u32 i = 0; i < n; i++) if (v[i].q != 1.0f) return 0;
    if (st->ztst != 1) for (u32 i = 1; i < n; i++) if (v[i].z != v[0].z) return 0;   /* many depths: particles in the scene */
    u32 per = st->prim == 2 ? 3 : 2;
    float cx = 0.5f * shown_w;
    float view_h = fminf((float)shown_h, (float)(st->scy1 - st->scy0 + 1));
    int moved = 0, kept = 0;
    for (u32 i = 0; i + per <= n; i += per) {   /* piece by piece: one batch may hold text and full-width bars */
        float x0 = v[i].x, x1 = v[i].x, y0 = v[i].y, y1 = v[i].y;
        for (u32 j = 1; j < per; j++) {
            x0 = fminf(x0, v[i + j].x); x1 = fmaxf(x1, v[i + j].x); y0 = fminf(y0, v[i + j].y); y1 = fmaxf(y1, v[i + j].y);
        }
        /* a full-width strip of a paletted bitmap, a line or two tall, is text: the pause menu's lines */
        int text_strip = st->tme && (st->tpsm & 0x7) >= 3 && st->tbw == st->fbw && y1 - y0 < 0.25f * view_h;   /* a bitmap as wide as the frame */
        if ((x1 - x0 >= 0.97f * shown_w && !text_strip) || (!st->tme && y1 - y0 >= 0.97f * view_h)) { kept = 1; continue; }
        for (u32 j = 0; j < per; j++) v[i + j].x = cx + (v[i + j].x - cx) * k;
        moved = 1;
    }
    /* a HUD window that clips what it draws moves with it */
    if (moved && !kept && st->scx1 < shown_w && (st->scx0 > 0 || st->scx1 + 1 < shown_w)) {
        st->scx0 = (u32)floorf(cx + ((float)st->scx0 - cx) * k);
        st->scx1 = (u32)(ceilf(cx + ((float)st->scx1 + 1.0f - cx) * k) - 1.0f);
    }
    return moved;
}
/* the helpers of "2D layers at 1x" (gsgl_flush_) */
static void box3(const gs_vertex *q, float *b) {   /* x0, y0, x1, y1 */
    b[0] = fminf(q[0].x, fminf(q[1].x, q[2].x)); b[1] = fminf(q[0].y, fminf(q[1].y, q[2].y));
    b[2] = fmaxf(q[0].x, fmaxf(q[1].x, q[2].x)); b[3] = fmaxf(q[0].y, fmaxf(q[1].y, q[2].y));
}
static int flat_rects(const gs_vertex *v, u32 n) {   /* all triangles: Q = 1, one edge level, one upright */
    for (u32 i = 0; i + 3 <= n; i += 3) {
        const gs_vertex *q = v + i;
        if (q[0].q != 1.0f || q[1].q != 1.0f || q[2].q != 1.0f) return 0;
        int level = q[0].y == q[1].y || q[1].y == q[2].y || q[0].y == q[2].y;
        int upright = q[0].x == q[1].x || q[1].x == q[2].x || q[0].x == q[2].x;
        if (!level || !upright) return 0;
        float a[4], b[4];
        box3(q, a);
        if (a[0] == a[2] || a[1] == a[3]) continue;   /* no area */
        int pair = 0;   /* its other half: the triangle before or after covers the same box */
        if (i >= 3) { box3(q - 3, b); pair = !memcmp(a, b, sizeof a); }
        if (!pair && i + 6 <= n) { box3(q + 3, b); pair = !memcmp(a, b, sizeof a); }
        if (!pair) return 0;
    }
    return n % 3 == 0;
}
static void rects_to_pixels(gs_vertex *v, u32 n) {   /* corners to whole GS pixels (up), texture kept in place */
    for (u32 i = 0; i + 3 <= n; i += 3) {
        gs_vertex *q = v + i, o[3] = { q[0], q[1], q[2] };
        float ex = o[1].x - o[0].x, ey = o[1].y - o[0].y, fx = o[2].x - o[0].x, fy = o[2].y - o[0].y;
        float d = ex * fy - fx * ey;
        if (d == 0.0f) continue;
        float su = o[1].s - o[0].s, sv = o[2].s - o[0].s, tu = o[1].t - o[0].t, tv = o[2].t - o[0].t;
        float sx = (su * fy - sv * ey) / d, sy = (sv * ex - su * fx) / d;
        float tx = (tu * fy - tv * ey) / d, ty = (tv * ex - tu * fx) / d;
        for (int k = 0; k < 3; k++) {
            float x = ceilf(o[k].x), y = ceilf(o[k].y), dx = x - o[k].x, dy = y - o[k].y;
            q[k].x = x; q[k].y = y;
            q[k].s = o[k].s + sx * dx + sy * dy; q[k].t = o[k].t + tx * dx + ty * dy;
        }
    }
}
/* Smoothing at a higher scale reads past the last texel the console reads: a movie (640 of its texture's 768 texels) had
   old memory as a thin line at the right and bottom edges. So a picture that fills the screen exactly gets a region clamp to
   the console's own texels: pixel i samples at u0 + i * du, bilinear, so up to half a texel around the first and last. */
static void clamp_axis(float a, float b, float pixels, u32 size, u32 *mode, u32 *lo, u32 *hi) {   /* a, b: texels at the near and far edge */
    float first = a - 0.5f, last = b - (b - a) / pixels + 0.5f;
    if (*mode >= 2 || !(b > a && first >= 0 && last <= (float)size)) return;   /* own region, flipped, or reads across the texture's edge */
    *mode = 2; *lo = (u32)first; *hi = (u32)ceilf(last) - 1;
}
static void picture_clamp(gs_draw_state *st, const gs_vertex *v) {   /* v: one flat rectangle, 6 vertices */
    int p = 0, q = 0;   /* the near and the far corner */
    for (int i = 1; i < 6; i++) { if (v[i].x + v[i].y < v[p].x + v[p].y) p = i; if (v[i].x + v[i].y > v[q].x + v[q].y) q = i; }
    for (int i = 0; i < 6; i++)   /* s goes with x and t with y only */
        if (v[i].s != (v[i].x == v[p].x ? v[p].s : v[q].s) || v[i].t != (v[i].y == v[p].y ? v[p].t : v[q].t)) return;
    float ks = st->fst ? 1.0f : (float)(1u << st->tw), kt = st->fst ? 1.0f : (float)(1u << st->th);
    clamp_axis(v[p].s * ks, v[q].s * ks, v[q].x - v[p].x, 1u << st->tw, &st->wms, &st->minu, &st->maxu);
    clamp_axis(v[p].t * kt, v[q].t * kt, v[q].y - v[p].y, 1u << st->th, &st->wmt, &st->minv, &st->maxv);
}
/* the triangles [0, nt) of v as runs in which no two overlap (shared edges do not count): cut[] gets each run's
   first triangle, the count is returned. A grid of 16-pixel cells, stamped per run, finds the candidates. */
static int tri_overlap(const gs_vertex *p, const gs_vertex *q) {
    const gs_vertex *t[2] = { p, q };
    for (int s = 0; s < 2; s++)
        for (int e = 0; e < 3; e++) {   /* separating axis: the normal of each edge */
            float nx = t[s][(e + 1) % 3].y - t[s][e].y, ny = t[s][e].x - t[s][(e + 1) % 3].x;
            float a0 = 1e30f, a1 = -1e30f, b0 = 1e30f, b1 = -1e30f;
            for (int k = 0; k < 3; k++) {
                float da = nx * p[k].x + ny * p[k].y, db = nx * q[k].x + ny * q[k].y;
                if (da < a0) a0 = da; if (da > a1) a1 = da; if (db < b0) b0 = db; if (db > b1) b1 = db;
            }
            if (nx == 0.0f && ny == 0.0f) continue;
            if (a1 <= b0 || b1 <= a0) return 0;   /* touching (a shared edge) is not overlapping */
        }
    return 1;
}
static u32 overlap_runs(const gs_vertex *v, u32 nt, u32 *cut) {
    enum { CW = 128, CH = 64, CS = 16 };
    static u32 stamp[CW * CH], head[CW * CH], run = 0;
    static u32 *nxt, *tri, cap; u32 used = 0, nc = 0;
    if (++run == 0) { memset(stamp, 0, sizeof stamp); run = 1; }   /* the stamp wrapped: no stale heads */
    cut[nc++] = 0;
    for (u32 i = 0; i < nt; i++) {
        const gs_vertex *p = v + i * 3;
        float x0 = p[0].x, x1 = x0, y0 = p[0].y, y1 = y0;
        for (int k = 1; k < 3; k++) { if (p[k].x < x0) x0 = p[k].x; if (p[k].x > x1) x1 = p[k].x; if (p[k].y < y0) y0 = p[k].y; if (p[k].y > y1) y1 = p[k].y; }
        int cx0 = (int)floorf(x0 / CS), cx1 = (int)floorf(x1 / CS), cy0 = (int)floorf(y0 / CS), cy1 = (int)floorf(y1 / CS);
        if (cx0 < 0) cx0 = 0; if (cy0 < 0) cy0 = 0; if (cx1 >= CW) cx1 = CW - 1; if (cy1 >= CH) cy1 = CH - 1;
        int hit = 0;
        for (int cy = cy0; cy <= cy1 && !hit; cy++)
            for (int cx = cx0; cx <= cx1 && !hit; cx++) {
                u32 c = cy * CW + cx;
                if (stamp[c] != run) continue;
                for (u32 e = head[c]; e && !hit; e = nxt[e]) hit = tri_overlap(v + tri[e] * 3, p);
            }
        if (hit) {
            if (nc == 64) return nc;   /* worst case: the rest goes in the last run (each run costs a full copy) */
            if (++run == 0) { memset(stamp, 0, sizeof stamp); run = 1; }
            cut[nc++] = i; used = 0;
        }
        for (int cy = cy0; cy <= cy1; cy++)
            for (int cx = cx0; cx <= cx1; cx++) {
                u32 c = cy * CW + cx;
                if (used + 2 > cap) {
                    u32 nc2 = cap ? cap * 2 : 4096; u32 *a = realloc(nxt, nc2 * sizeof *nxt); if (a) nxt = a; u32 *b = realloc(tri, nc2 * sizeof *tri); if (b) tri = b;
                    if (!a || !b) return nc;   /* no memory: no more splitting */
                    cap = nc2;
                }
                u32 e = ++used;
                if (stamp[c] != run) { stamp[c] = run; head[c] = 0; }
                tri[e] = i; nxt[e] = head[c]; head[c] = e;
            }
    }
    return nc;
}
/* a copy of the target's scissor rectangle, taken before the batch: the shader reads the destination's alpha
   from it (ALPHA C = Ad, DATE); GL u_dstc on unit 7, Vulkan the draw record's t1.w */
static dtex dst_copy(target *t, const int *srect) {
    static dtex adst; static int adst_w, adst_h;
    int w = (int)(t->w * S), h = TH * S;
    if (!adst || w > adst_w || h > adst_h) {
        if (adst) dev_tex_free(adst);
        adst_w = w > adst_w ? w : adst_w; adst_h = h > adst_h ? h : adst_h;
        adst = dev_tex_new(adst_w, adst_h, DF_RGBA8);
    }
    dev_copy_rect(t->tex, srect[0], srect[1], adst, srect[0], srect[1], srect[2], srect[3]);
    n_ad_copies++;
    return adst;
}
static void gsgl_flush_(void) {
    if (!have) return;
    have = 0;
    u32 n = nv; nv = 0;
    if (!n) return;
    gs_draw_state st = cur;
    int srect[4] = { 0, 0, 0, 0 };
    {   /* GS_DATE_LOG=1 (diagnostic): batches with the destination alpha test or blending with
           destination alpha, both not modelled (docs/gs-date-design.md); 400 lines at most */
        static int on = -1, nlog; if (on < 0) { const char *e = getenv("GS_DATE_LOG"); on = e && *e == '1'; }
        static u64 sig[64]; static int nsig;
        u64 sg = (u64)st.date | (u64)st.datm << 1 | (u64)st.fpsm << 2 | (u64)(st.fbmsk >> 24) << 8 | (u64)st.abe << 16 | (u64)st.alpha_a << 17 |
                 (u64)st.alpha_b << 19 | (u64)st.alpha_c << 21 | (u64)st.alpha_d << 23 | (u64)st.fba << 25 | (u64)st.tme << 26 | (u64)st.prim << 27 | (u64)st.fbp << 32;
        int known = 0; for (int q = 0; q < nsig; q++) if (sig[q] == sg) known = 1;
        if (on && (st.date || (st.abe && st.alpha_c == 1)) && !known && nsig < 64 && nlog < 400) {
            sig[nsig++] = sg; nlog++;
            float x0 = vb[0].x, x1 = x0, y0 = vb[0].y, y1 = y0;
            for (u32 k = 1; k < n; k++) { if (vb[k].x < x0) x0 = vb[k].x; if (vb[k].x > x1) x1 = vb[k].x; if (vb[k].y < y0) y0 = vb[k].y; if (vb[k].y > y1) y1 = vb[k].y; }
            LOG("gsdate: frame %llu date %u datm %u fb %x/%x msk %08x abe %u(%u%u%u%u fix %u) fba %u pabe %u tme %u prim %u verts %u z %u/%u box %.0f,%.0f-%.0f,%.0f\n",
                (unsigned long long)g_frame, st.date, st.datm, st.fbp, st.fpsm, st.fbmsk, st.abe, st.alpha_a, st.alpha_b, st.alpha_c, st.alpha_d,
                st.alpha_fix, st.fba, st.pabe, st.tme, st.prim, n, st.zbp, st.ztst, x0, y0, x1, y1);
        }
    }
    if (g_log_gs > 1)
        LOG("gs: batch %u verts prim %u fb %x/%u/%x msk %x tme %u tex %x/%u/%x %ux%u fst %u tfx %u mag %u min %u abe %u(%u%u%u%u) z %u/%u/%u sc %u,%u-%u,%u v0 %.1f,%.1f c %02x%02x%02x%02x st %.3f,%.3f,%.3f\n",
            n, st.prim, st.fbp, st.fbw, st.fpsm, st.fbmsk, st.tme, st.tbp, st.tbw, st.tpsm, 1u << st.tw, 1u << st.th, st.fst, st.tfx, st.mmag, st.mmin,
            st.abe, st.alpha_a, st.alpha_b, st.alpha_c, st.alpha_d, st.zbp, st.ztst, st.zmsk, st.scx0, st.scy0, st.scx1, st.scy1,
            vb[0].x, vb[0].y, vb[0].r, vb[0].g, vb[0].b, vb[0].a, vb[0].s, vb[0].t, vb[0].q);
    if (g_log_gs > 1 && st.tme && st.mxl)
        LOG("gs:   mip mxl %u mmin %u mmag %u lcm %u l %u k %03x  levels %x/%u %x/%u %x/%u %x/%u\n", st.mxl, st.mmin, st.mmag, st.lcm, st.mipl, st.mipk,
            st.miptbp[0], st.miptbw[0], st.miptbp[1], st.miptbw[1], st.miptbp[2], st.miptbw[2], st.miptbp[3], st.miptbw[3]);
    if (g_log_gs > 2) for (u32 i = 0; i < n; i++)
        LOG("   v%u %.2f,%.2f z %.6g c %02x%02x%02x%02x stq %g,%g,%g\n", i, vb[i].x, vb[i].y, vb[i].z, vb[i].r, vb[i].g, vb[i].b, vb[i].a, vb[i].s, vb[i].t, vb[i].q);
    {   /* GS_SKIP="fbp/fpsm/tbp/tpsm/abcd;..." (diagnostic, hex, * = any): drop matching batches to find
           which pass makes a fault. Example: GS_SKIP="1800/a" drops every draw to 0x1800 as CT16S
           (fields left out match anything) */
        static int init; static struct { long v[5]; } rule[8]; static int nrule;
        if (!init) {
            init = 1; const char *e = getenv("GS_SKIP");
            for (const char *p = e; p && *p && nrule < 8; ) {
                for (int k = 0; k < 5; k++) {
                    if (*p == '*') { rule[nrule].v[k] = -1; p++; } else { char *q; rule[nrule].v[k] = strtol(p, &q, 16); p = q; }
                    if (*p == '/') p++; else { for (int j = k + 1; j < 5; j++) rule[nrule].v[j] = -1; break; }
                }
                nrule++; while (*p && *p != ';') p++; if (*p == ';') p++;
            }
            if (nrule) LOG("gs: GS_SKIP %s (%d rules)\n", e, nrule);
        }
        for (int r = 0; r < nrule; r++) {
            long abcd = st.abe ? (long)(st.alpha_a << 12 | st.alpha_b << 8 | st.alpha_c << 4 | st.alpha_d) : -2;
            long got[5] = { (long)st.fbp, (long)st.fpsm, st.tme ? (long)st.tbp : -2, st.tme ? (long)st.tpsm : -2, abcd };
            int hit = 1; for (int k = 0; k < 5; k++) if (rule[r].v[k] != -1 && rule[r].v[k] != got[k]) hit = 0;
            if (hit) return;
        }
    }
    if (depth_to_colour(&st, vb, n)) return;   /* Tenchu's depth fog: Z16 texture into a CT16 view */
    if (!is_color_psm(st.fpsm)) {
        static int once; if (!once++) LOG("gs: draw to frame psm %x not supported\n", st.fpsm);
        return;
    }
    int narrowed = 0;
    {   /* HUD and pause text keep their shape at wide screens (squeeze_hud). First: the culling, the rows and the
           1x snap below must see where the pieces end up */
        float k = hud_factor(); u32 ty;
        /* not a drawn picture of the screen; a narrower one is an atlas the game composed (the pause menu's lines) */
        if (k < 1.0f && !(st.tme && st.tbw == st.fbw && is_color_psm(st.tpsm) && find_target(st.tbp, st.tbw, st.tpsm, &ty)))
            narrowed = squeeze_hud(&st, vb, n, st.fbw * 64, k);
    }
    /* bounding box: a batch wholly outside the scissor draws nothing, so it is
     * dropped before its texture is looked up (no decode, no write-back) */
    float xmin = vb[0].x, xmax = vb[0].x, ymin = vb[0].y, ymax = vb[0].y;
    for (u32 i = 1; i < n; i++) {
        float x = vb[i].x, y = vb[i].y;
        if (x < xmin) xmin = x; if (x > xmax) xmax = x;
        if (y < ymin) ymin = y; if (y > ymax) ymax = y;
    }
    /* motion_blur = 0: leave out the stealth kill's blur, the other frame buffer laid enlarged over this one (mixed by FIX) */
    if (!g_cfg.motion_blur && st.tme && st.fst && st.abe && !st.alpha_a && st.alpha_b == 1 && st.alpha_c == 2 && st.alpha_d == 1 && st.prim == 2 && n == 6 &&
        st.tpsm == PSMCT24 && st.fpsm == PSMCT32 && st.tbp != st.fbp && st.tbw == st.fbw && st.ztst == 2 && xmax - xmin >= 512.0f && fabsf((vb[1].s - vb[2].s) - (vb[1].x - vb[2].x)) > 1.0f && flat_rects(vb, n)) return;
    if (xmax < (float)st.scx0 - 1 || xmin > (float)st.scx1 + 1 || ymax < (float)st.scy0 - 1 || ymin > (float)st.scy1 + 1) {
        n_culled++;
        return;
    }
    if (ymax < 0) ymax = 0;
    u32 rows = (u32)ymax + 1;
    if (rows > st.scy1 + 1) rows = st.scy1 + 1;
    if (rows > TH) rows = TH;

    /* 2D layers at 1x (menus, HUD, text, movies). WRC draws these as screen rectangles (sprites or
       triangle pairs) with Q = 1; 3D has a perspective Q. A depth-tested sprite is a particle in the
       world, and a texture that is a drawn picture is a full-screen effect: both keep the 3D resolution.
       Edges go to the pixels the console covers and each S x S block takes one texel, so a picture
       looks as at 1x: no seams between tiles or glyphs. Not a piece made narrower for a wide picture: at 32:9 a
       letter has 3 console pixels left and runs into the next one. */
    int snap = 0;
    if (S > 1 && !narrowed && !g_cfg.scaled_2d && st.tme && st.prim == 2 && !(st.sprite && st.ztst != 1)) {
        u32 ty;
        if (flat_rects(vb, n) && !(is_color_psm(st.tpsm) && find_target(st.tbp, st.tbw, st.tpsm, &ty))) {
            snap = S;
            rects_to_pixels(vb, n);
        }
    }

    u32 yoff = 0;
    target *t = find_target(st.fbp, st.fbw, st.fpsm, &yoff);
    if (!t) t = target_create(st.fbp, st.fbw, st.fpsm, rows);
    else if (yoff + rows > t->hmax) target_grow(t, yoff + rows);

    u64 tc0 = __rdtsc();
    /* texture */
    dtex tex = 0; float tmx = 1, tmy = 1, tox = 0, toy = 0; int rt24 = 0, src_hd = 0;
    /* Mipmapping (TEX1 MXL > 0, MMIN 2..5). The game uploads only the levels
     * from the needed level of detail down (vif1_intc_handler 0x107668), so a
     * distant object's TEX0 base (level 0) is often TBP 0. If no vertex can
     * reach level 0 (LOD >= 1 everywhere: Q is linear in screen space, so the
     * largest |Q| is at a vertex), level 0 is not decoded at all. */
    dtex miptex[7] = { 0 };
    const texrep *rep = 0;
    u32 mxl_use = st.tme && st.mxl && st.mmin >= 2 ? st.mxl : 0;
    float mipk = (float)((st.mipk & 0x800) ? (int)st.mipk - 0x1000 : (int)st.mipk) / 16.0f;
    int skip0 = 0;
    if (mxl_use) {
        float lodmin;
        if (st.lcm || st.fst) lodmin = mipk;
        else {
            float qmax = 0;
            for (u32 i = 0; i < n; i++) { float a = fabsf(vb[i].q); if (a > qmax) qmax = a; }
            lodmin = qmax > 0 ? log2f(1.0f / qmax) * (float)(1u << st.mipl) + mipk : 1e9f;
        }
        skip0 = lodmin >= 1.0f;
        if (skip0) n_mip_skip0++;
        if (texpack_wanted()) skip0 = 0;   /* its name is the hash of level 0 */
        n_mip_batches++;
    }
    if (st.tme) {
        u32 tyoff = 0;
        target *src = is_color_psm(st.tpsm) ? find_target(st.tbp, st.tbw, st.tpsm, &tyoff) : 0;
        if (src) {
            tex = src->tex; tmx = tmy = (float)S; toy = (float)(tyoff * S);
            rt24 = st.tpsm == PSMCT24; src_hd = src->hd;
            if (src == t) {   /* sampling the target being drawn: work from a copy */
                int w = t->w * S, h = TH * S;
                if (!fb_tex || fb_w != w || fb_h != h) {
                    if (fb_tex) dev_tex_free(fb_tex);
                    fb_tex = dev_tex_new(w, h, DF_RGBA8); fb_w = w; fb_h = h;
                }
                dev_copy_rect(t->tex, 0, 0, fb_tex, 0, 0, w, (int)(t->hmax * S)); n_selfcopy++;
                tex = fb_tex;
            }
        } else {
            tex = skip0 ? dummy_tex() : texture_from_memory(&st);
            /* a texture pack's larger picture (now: the mip loop below moves tc_last) */
            if (!skip0 && tc_last->hash) rep = texpack_get(tc_last->hash, 1u << st.tw, 1u << st.th);
            if (S > 1 && g_cfg.scaled_2d && st.prim == 2 && n == 6 && st.mmag && !st.mxl && xmin == (float)st.scx0 && xmax == (float)st.scx1 + 1 &&
                ymin == (float)st.scy0 && ymax == (float)st.scy1 + 1 && flat_rects(vb, n)) picture_clamp(&st, vb);
        }
        /* GS mipmapping: levels 1..MXL from MIPTBP1/2, halving in size */
        for (u32 k = 1; k <= mxl_use; k++) {
            gs_draw_state m = st;
            m.tbp = st.miptbp[k - 1]; m.tbw = st.miptbw[k - 1];
            m.tw = st.tw > k ? st.tw - k : 0; m.th = st.th > k ? st.th - k : 0;
            miptex[k] = texture_from_memory(&m);
        }
    }

    ft_tex += __rdtsc() - tc0; tc0 = __rdtsc();
    /* target + depth */
    dev_batch B; memset(&B, 0, sizeof B);
    B.color = t->tex; B.vw = (int)(t->w * S); B.vh = TH * S;
    int need_z = (st.ztst != 1) || !st.zmsk;
    if (need_z) {
        dtex z = depth_for(t, st.zbp);
        t->ztex = z; t->zbp = st.zbp;
        B.depth = z; B.ztest = 1 + (int)st.ztst; B.zwrite = !st.zmsk;
        if (!st.zmsk)   /* this draw writes depth: the GPU copy is the newer one in the scissor columns */
            for (int i = 0; i < 16; i++) if (zt[i].used && zt[i].tex == z) {
                u32 x1 = st.scx1 < 2047 ? st.scx1 : 2047;
                if (st.scx0 <= x1) memset(zt[i].local + st.scx0, 0, x1 - st.scx0 + 1);
            }
    }
    {
        int x0 = (int)st.scx0, x1 = (int)st.scx1 + 1, y0 = (int)st.scy0 + (int)yoff, y1 = (int)st.scy1 + 1 + (int)yoff;
        if (x1 > (int)t->w) x1 = t->w;
        if (y1 > TH) y1 = TH;
        if (x1 < x0) x1 = x0;
        if (y1 < y0) y1 = y0;
        B.scissor[0] = x0 * S; B.scissor[1] = y0 * S; B.scissor[2] = (x1 - x0) * S; B.scissor[3] = (y1 - y0) * S;
        srect[0] = x0 * S; srect[1] = y0 * S; srect[2] = (x1 - x0) * S; srect[3] = (y1 - y0) * S;
    }
    u32 m = st.fbmsk;
    int is16 = st.fpsm == PSMCT16 || st.fpsm == PSMCT16S;
    u32 full = is16 ? 0xf8 : 0xff;        /* a 16-bit pixel keeps bits 3-7 of each channel */
    int ma = (m >> 24) != 0xff;
    if (st.fpsm == PSMCT24) ma = 0;
    if (is16) ma = !(m & 0x80000000u);
    int cm[4] = { (m & full) != full, ((m >> 8) & full) != full, ((m >> 16) & full) != full, ma };
    memcpy(B.cm, cm, sizeof cm);
    /* FBMSK bits inside a written channel: merge with the old pixel in the resolve pass */
    u32 bitmask = 0;
    for (int c = 0; c < 3; c++) { u32 b = (m >> (8 * c)) & full; if (cm[c] && b) bitmask |= b << (8 * c); }
    if (!is16 && st.fpsm != PSMCT24 && cm[3] && (m >> 24)) bitmask |= m & 0xff000000u;

    dev_uniforms *u = &B.u;
    u->rtsize[0] = (float)t->w; u->rtsize[1] = (float)TH;
    u->half = 0.5f / S;
    u->yoff = (float)yoff;
    u->tme = st.tme;
    u->mxl = (int)mxl_use;
    if (mxl_use) {
        u->mmin = (int)st.mmin; u->lcm = (int)st.lcm; u->mipl = (int)st.mipl; u->mipk = mipk;
        for (u32 k = 1; k <= mxl_use; k++) B.tex[k] = miptex[k];
    }
    B.tex[0] = tex;
    if (st.tme) {
        u->fst = st.fst; u->tfx = st.tfx; u->tcc = st.tcc;
        u->linear = st.mmag;   /* magnification filter stands in for both */
        u->rt24 = rt24; u->aem = st.aem; u->ta0 = (float)st.ta0;
        u->tsize[0] = (float)(1u << st.tw); u->tsize[1] = (float)(1u << st.th);
        u->tmap[0] = tmx; u->tmap[1] = tmy; u->tmap[2] = tox; u->tmap[3] = toy;
        u->wrap[0] = st.wms; u->wrap[1] = st.wmt;
        u->region[0] = st.minu; u->region[1] = st.maxu; u->region[2] = st.minv; u->region[3] = st.maxv;
    }
    u->atst = st.atst; u->aref = st.aref;
    u->fge = st.fge;
    u->fogcol[0] = (float)(st.fogcol & 0xff); u->fogcol[1] = (float)((st.fogcol >> 8) & 0xff); u->fogcol[2] = (float)((st.fogcol >> 16) & 0xff);
    u->fba = st.fba;
    /* a texture that is a drawn picture holds S x S samples a pixel: the copies that make the screen
       (and every effect) must carry them over, or the picture drops to 1x there. Not a surface in the 3D scene (water
       with a pattern the game composed at 1x): that is read as any texture, smooth between its pixels */
    u->snap = snap ? snap : (S > 1 && st.tme && u->tmap[0] > 1.0f && (st.ztst == 1 || st.fst || st.prim != 2 || flat_rects(vb, n)) ? S :
        S > 1 && st.tme && u->tmap[0] > 1.0f && st.mmag && !st.mxl && src_hd ? -1 : 0);
    if (cm[0] | cm[1] | cm[2]) t->hd = rep != 0;
    if (st.abe) {
        int as = st.alpha_a == 0, bs = st.alpha_b == 0, ds = st.alpha_d == 0;
        int ad = st.alpha_a == 1, bd = st.alpha_b == 1, dd = st.alpha_d == 1;
        int neg_s = (as - bs) < 0 && !ds, neg_d = (ad - bd) < 0 && !dd;
        B.blend = 1; B.blend_eq = neg_s ? 2 : neg_d ? 1 : 0;
        u->abe = 1;
        u->csel = st.alpha_c;
        u->pabe = st.pabe;
        u->abd[0] = as - bs; u->abd[1] = ds; u->abd[2] = ad - bd; u->abd[3] = dd;
        u->sgn[0] = neg_s; u->sgn[1] = neg_d;
        u->fix = (float)st.alpha_fix;
        if (st.alpha_c == 1 && t->psm == PSMCT32) {
            /* ALPHA C = Ad: the factor is the destination's alpha (Tenchu's depth fog, (Cd - Cs) * Ad + Cs).
               The shader reads it from a copy of the target's scissor rectangle, taken before the batch (a
               batch that changes alpha under itself sees the old value). GL: u_dstc on unit 7; Vulkan: the
               copy's array index in the draw record (t1.w). */
            B.dst = dst_copy(t, srect);
        }
    }
    int date = st.date && is_color_psm(st.fpsm) && st.fpsm != PSMCT24;
    if (date) {   /* DATE: pixels pass only where the destination's alpha bit 7 (CT16: bit 15, stored as 0x80) equals DATM
                     (Tenchu lays its water ripple back over the screen only where the water set that bit); the shader
                     reads it from the same copy as Ad */
        u->pabe = (st.abe ? st.pabe : 0) | 2 | (st.datm ? 4 : 0);
        if (!B.dst) B.dst = dst_copy(t, srect);
    }

    static int no_wrap = -1; if (no_wrap < 0) no_wrap = getenv("GS_NO_WRAP") != 0;   /* GS_NO_WRAP=1: clamp as before (comparison) */
    int wrap = st.abe && !st.colclamp && !no_wrap;
    /* a blend coefficient above 1 (the GS factor reaches 2): a fixed-point target clamps blend factors to 1 (GL and
       Vulkan), so these go through the float copy. Tenchu's water caustics, (Cd - 0) * As + Cd, brightened nothing
       without it. The source coefficient is (A=Cs) - (B=Cs) times the factor, plus 1 for D=Cs; the same for Cd. */
    int big = 0;
    if (st.abe && st.alpha_a != st.alpha_b) {
        float fmax = -1.0f;   /* the largest factor this batch can use; < 0: not known from the batch */
        if (st.alpha_c == 2) fmax = st.alpha_fix / 128.0f;
        else if (st.alpha_c == 0 && !(st.tme && st.tcc)) { u32 am = 0; for (u32 i = 0; i < n; i++) if (vb[i].a > am) am = vb[i].a; fmax = am / 128.0f; }
        int ks = (st.alpha_a == 0) - (st.alpha_b == 0), kd = (st.alpha_a == 1) - (st.alpha_b == 1);
        int ds = st.alpha_d == 0, dd = st.alpha_d == 1;
        if (fmax >= 0.0f) big = fabsf(ks * fmax + ds) > 1.0f || fabsf(kd * fmax + dd) > 1.0f;   /* a subtracted term too (the blend's sign) */
        else big = (ks > 0 && ds) || (kd > 0 && dd);   /* factor unknown (texture or destination alpha): 1 + factor */
    }
    int merge = (g_vkdev || wprog) && (wrap || bitmask || big);
    if (merge) {
        wrap_begin(t, bitmask != 0, srect);
        B.color = wrap_tex;   /* the batch goes into the float copy; the viewport stays the target's */
        if (wrap && !n_wrap++) LOG("gs: colour wrap (COLCLAMP 0) drawing at frame %llu\n", (unsigned long long)g_frame);
        if (bitmask && !n_bitmask++) LOG("gs: FBMSK %08x (bits inside channels) at frame %llu\n", st.fbmsk, (unsigned long long)g_frame);
    }

    ft_state += __rdtsc() - tc0; tc0 = __rdtsc();
    if (rep) {
        /* The replacement is K times the original: the shader addresses it as a K times larger texture, so the size,
           the region and (texel coordinates) the vertices scale. Its own mip chain, chosen by screen derivatives
           (mmin 8, which the GS does not have), stands in for the game's. */
        int K = rep->K;
        B.u.snap = 0;   /* the pack's detail is the point: not held to the PS2 sample (menus and HUD at 1x) */
        for (int k = 0; k < rep->levels; k++) B.tex[k] = rep->tex;   /* one image; the shader picks its mip level */
        B.u.mxl = rep->levels - 1; B.u.mmin = 8;
        B.u.tsize[0] *= (float)K; B.u.tsize[1] *= (float)K;
        for (int a = 0; a < 2; a++) {
            int *mn = &B.u.region[2 * a], *mx = &B.u.region[2 * a + 1];
            if (B.u.wrap[a] == 2) { *mn *= K; *mx = *mx * K + K - 1; }            /* region clamp */
            else if (B.u.wrap[a] == 3) { *mn = (*mn * K) | (K - 1); *mx *= K; }   /* region repeat: mask, fix */
            else continue;
            /* no mip level whose texels reach over the region's edge into the picture beside it */
            int edges = B.u.wrap[a] == 2 ? *mn | (*mx + 1) : *mx | (*mn + 1);
            while (edges & ((1 << B.u.mxl) - 1)) B.u.mxl--;
        }
        if (B.u.fst) for (u32 i = 0; i < n; i++) { vb[i].s *= (float)K; vb[i].t *= (float)K; }
    }
    B.lines = st.prim == 1;
    const gs_vertex *dv = vb;
    if (B.lines && (S > 1 || date || big)) {   /* upscaled (or a batch drawn in runs, below): a GS line is one GS pixel thick, so draw it as a quad S rows (or columns) wide.
                                 A one-pixel GL line covered 1 row of S: Tenchu's water ripple (224 lines of the
                                 picture, each shifted) left the other rows unshifted, as stripes */
        static gs_vertex q[MAXV * 3]; u32 m = 0;
        if (water_rows(&st, vb, n, B.u.tmap[0], B.u.tsize[0])) m = water_quads(q, vb, n, B.u.tsize[0]);
        else for (u32 i = 0; i + 1 < n; i += 2) {
            gs_vertex a = vb[i], b = vb[i + 1], a2 = a, b2 = b;
            if (fabsf(b.x - a.x) >= fabsf(b.y - a.y)) { a2.y += 1.0f; b2.y += 1.0f; } else { a2.x += 1.0f; b2.x += 1.0f; }
            q[m++] = a; q[m++] = b; q[m++] = a2; q[m++] = b; q[m++] = b2; q[m++] = a2;
        }
        dv = q; n = m; B.lines = 0;
    }
    /* alpha test: pass 1 draws what passes; pass 2 what fails, with AFAIL's masks */
    int two = st.atst != 1 && st.afail != 0;
    B.pass0 = st.atst != 0 || !two; B.pass1 = two; B.afail = (int)st.afail;
    if ((date || big) && !B.lines && n > 3) {
        /* DATE reads a copy of the destination taken before the batch, and the float copy clamps at the end of the
           batch: a triangle drawn over an earlier one of the same batch must see that one's result. The batch goes
           in runs without overlapping triangles, with a fresh copy (or a clamp) between runs (Codex review) */
        static u32 cut[65]; u32 nc = overlap_runs(dv, n / 3, cut);
        for (u32 r = 0; r < nc; r++) {
            u32 a = cut[r], b = r + 1 < nc ? cut[r + 1] : n / 3;
            if (r) {   /* copy only the run's bounds (one pixel wider), inside the scissor: up to 63 copies a batch */
                float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
                for (u32 k = a * 3; k < b * 3; k++) {
                    if (dv[k].x < x0) x0 = dv[k].x; if (dv[k].x > x1) x1 = dv[k].x;
                    if (dv[k].y < y0) y0 = dv[k].y; if (dv[k].y > y1) y1 = dv[k].y;
                }
                y0 += (float)yoff; y1 += (float)yoff;   /* vertices are target rows less yoff (the shader adds it) */
                x0 = fmaxf(x0, -8.0f); y0 = fmaxf(y0, -8.0f); x1 = fminf(x1, 8192.0f); y1 = fminf(y1, 8192.0f);   /* no int overflow */
                int rr[4] = { (int)floorf(x0 - 1) * S, (int)floorf(y0 - 1) * S, (int)ceilf(x1 + 1) * S, (int)ceilf(y1 + 1) * S };
                if (rr[0] < srect[0]) rr[0] = srect[0]; if (rr[1] < srect[1]) rr[1] = srect[1];
                if (rr[2] > srect[0] + srect[2]) rr[2] = srect[0] + srect[2]; if (rr[3] > srect[1] + srect[3]) rr[3] = srect[1] + srect[3];
                rr[2] -= rr[0]; rr[3] -= rr[1];
                if (rr[2] > 0 && rr[3] > 0) {
                    if (merge) { wrap_end(t, cm, wrap, bitmask, bitmask != 0); wrap_begin(t, bitmask != 0, rr); B.color = wrap_tex; }
                    if (B.dst) B.dst = dst_copy(t, rr);   /* DATE or ALPHA C = Ad */
                }
            }
            dev_draw_batch(&B, dv + a * 3, (b - a) * 3);
        }
    } else dev_draw_batch(&B, dv, n);
    if (merge) wrap_end(t, cm, wrap, bitmask, bitmask != 0);
    t->dirty = 1; t->clean = 0;
    ft_draw += __rdtsc() - tc0;
    n_batches++; n_draw_verts += n;
}

/* ---- coherence with local memory -------------------------------------------- */
void gsgl_sync_vram(u32 b0, u32 b1) {
    gsgl_flush();   /* always: skipping it when no target overlaps changed the picture (2026-11-22) */
    for (int i = 0; i < NT; i++)
        if (tg[i].used && tg[i].dirty && overlaps(&tg[i], b0, b1)) {
            u32 r0, r1; rows_for_blocks(&tg[i], b0, b1, &r0, &r1);
            target_download_rows(&tg[i], r0, r1);
        }
}

/* The same for a rectangle a GS transfer reads (local->local, local->host): the
 * EE may use those pixels as data (Mat Hoffman 2, Boston), so they are taken at
 * the GS sample points. Rows written back earlier in the frame are not redone. */
void gsgl_sync_vram_exact(u32 b0, u32 b1) { exact_dl = 1; gsgl_sync_vram(b0, b1); exact_dl = 0; }

/* 1 when local memory [b0, b1] may differ from what the GPU holds: a dirty
 * target overlaps it, or the pending batch draws (frame or Z) into it. gs.c's
 * CLUT load uses it to skip gsgl_sync_vram (and its flush) when nothing can have
 * changed there: WRC loads ~1300 CLUTs a frame, and flushing at each one split
 * every frame into thousands of tiny draw calls. */
int gsgl_vram_needs_sync(u32 b0, u32 b1) {
    for (int i = 0; i < NT; i++)
        if (tg[i].used && tg[i].dirty && overlaps(&tg[i], b0, b1)) return 1;
    if (have && nv) {
        u32 h = cur.scy1 + 1, w = cur.fbw * 64, f0, f1;
        if (!w) w = 64;
        gs_rect_blocks(cur.fpsm, cur.fbp, cur.fbw, 0, 0, w, h, &f0, &f1);
        if (!(b1 < f0 || b0 > f1)) return 1;
        if (!cur.zmsk) {
            gs_rect_blocks(cur.zpsm | 0x30, cur.zbp, cur.fbw, 0, 0, w, h, &f0, &f1);
            if (!(b1 < f0 || b0 > f1)) return 1;
        }
    }
    return 0;
}

/* Texture decode from memory a target covers. Exact would be a write-back
 * every time the target was drawn to since. Woodward Camp textures meshes
 * from TBP 0 (inside frame buffer 0) while drawing into that same buffer, ~20
 * times a frame, each a GPU stall. Those texels are whatever is being drawn,
 * so a write-back once per frame per target is used instead; GS_EXACT_SYNC=1
 * restores the exact behaviour. Not checked against hardware. */
static u64 n_sync_skipped, n_async_reads;
/* Asynchronous variant of the above (default): when present() ends a frame,
 * the page rows textures read from dirty targets during that frame are read
 * back into a pixel buffer object without waiting; the next frame's first
 * texture read from that target copies them into local memory. A synchronous
 * glReadPixels here made the CPU wait for the GPU about once a frame, which
 * was the in-game stutter (490 of 8340 frames over 17 ms -> 16). */
#define CAP_EVERY 2   /* capture every 2nd frame into one of two buffers, use it 2 frames later */
static void async_issue(target *t) {
    if (!t->want_rows || !t->dirty || !t->hmax) { t->want_rows = 0; return; }
    if (g_frame % CAP_EVERY) return;                 /* keep collecting rows until the next capture frame */
    int k = (int)((g_frame / CAP_EVERY) & 1);
    if (t->cap[k].pending) return;                   /* not consumed yet: skip this capture */
    u32 ph = page_h(t->psm), lo = 31, hi = 0;
    for (u32 r = 0; r < 32; r++) if (t->want_rows & (1u << r)) { if (r < lo) lo = r; if (r > hi) hi = r; }
    u32 y0 = lo * ph, y1 = (hi + 1) * ph;
    if (y1 > t->hmax) y1 = t->hmax;
    if (y1 <= y0) { t->want_rows = 0; return; }
    { u64 _c = __rdtsc(); dev_read_down_async(t->tex, S, 0, (int)y0, (int)t->w, (int)(y1 - y0), t, k); g_tw[0] += __rdtsc() - _c; }
    t->cap[k].rows = t->want_rows; t->cap[k].y0 = y0; t->cap[k].h = y1 - y0; t->cap[k].pending = 1; t->cap[k].frame = g_frame;
    t->want_rows = 0;
    n_async_reads++;
}
/* copy the newest capture that is at least CAP_EVERY frames old into local memory */
static void async_consume_(target *t);
static void async_consume(target *t) {
    u64 _c = __rdtsc(); async_consume_(t); g_tw[4] += __rdtsc() - _c;
}
static void async_consume_(target *t) {
    int k = -1;
    for (int j = 0; j < 2; j++)
        if (t->cap[j].pending && g_frame >= t->cap[j].frame + CAP_EVERY && (k < 0 || t->cap[j].frame > t->cap[k].frame)) k = j;
    if (k < 0) return;
    for (int j = 0; j < 2; j++) if (t->cap[j].pending && t->cap[j].frame <= t->cap[k].frame) t->cap[j].pending = 0;   /* older ones are superseded */
    const u32 *pix = dev_async_map(t, k);
    if (pix) {
        u32 ph = page_h(t->psm);
        int s16 = t->psm == PSMCT16 || t->psm == PSMCT16S;
        for (u32 y = 0; y < t->cap[k].h; y++) {
            u32 gy = t->cap[k].y0 + y, r = gy / ph;
            if (!(t->cap[k].rows & (1u << r)) || (t->clean & (1u << r))) continue;   /* not asked for, or memory already exact */
            const u32 *row = pix + (size_t)y * t->w;
            if (!s16) gs_write_row32(t->psm, t->fbp, t->fbw, gy, t->w, row);
            else for (u32 x = 0; x < t->w; x++) {
                u32 c = row[x];
                gs_write_pixel(t->psm, t->fbp, t->fbw, x, gy,
                               ((c >> 3) & 31) | (((c >> 11) & 31) << 5) | (((c >> 19) & 31) << 10) | ((c >> 31) << 15));
            }
        }
        dev_async_unmap(t, k);
        u32 b0, b1; gs_rect_blocks(t->psm, t->fbp, t->fbw, 0, t->cap[k].y0, t->w, t->cap[k].h, &b0, &b1); bump_blocks(b0, b1);
    }
}
static void async_issue_all(void) {
    for (int i = 0; i < NT; i++) if (tg[i].used) async_issue(&tg[i]);
}

const char *g_dl_why;
static void sync_for_texture(u32 b0, u32 b1) {
    g_dl_why = "texture";
    /* 1 exact (default since mipmapping: the TBP 0 reads were level 0 of
     * mipmapped textures that are never sampled, now not decoded at all);
     * 0 GS_ASYNC_TEX_SYNC=1: write-back 2-4 frames late via PBO;
     * 2 GS_SYNC_PER_FRAME=1: once per frame, synchronous */
    static int mode = -1;
    if (mode < 0) mode = getenv("GS_ASYNC_TEX_SYNC") ? 0 : getenv("GS_SYNC_PER_FRAME") ? 2 : 1;
    gsgl_flush();
    for (int i = 0; i < NT; i++) {
        target *t = &tg[i];
        if (!t->used || !t->dirty || !overlaps(t, b0, b1)) continue;
        u32 r0, r1; rows_for_blocks(t, b0, b1, &r0, &r1);
        if (mode == 1) { target_download_rows(t, r0, r1); continue; }
        if (t->synced_frame != g_frame + 1) { t->synced_frame = g_frame + 1; t->synced_rows = 0; if (mode == 0) async_consume(t); }
        if (mode == 0) {
            for (u32 r = r0; r < r1 && r < 32; r++) t->want_rows |= 1u << r;
            n_sync_skipped++;
            continue;
        }
        for (u32 r = r0; r < r1 && r < 32; r++) {
            if (t->synced_rows & (1u << r)) { if (!(t->clean & (1u << r))) n_sync_skipped++; continue; }
            target_download_rows(t, r, r + 1);
            t->synced_rows |= 1u << r;
        }
    }
}

static int is_z_psm(u32 p) { return p == PSMZ32 || p == PSMZ24 || p == PSMZ16 || p == PSMZ16S; }
/* GPU depth -> local memory for a rectangle of a Z buffer the EE is about to
 * read with a GS transfer (local->local or local->host). Depth lives only on the
 * GPU otherwise. Mat Hoffman 2's Boston water reads rasterised Z values back as
 * vertex data. Only the Z buffer attached to a render target of the same width
 * is known here; columns last written by a transfer are left alone. */
static void gsgl_sync_z_(u32 zbp, u32 zbw, u32 zpsm, u32 x, u32 y, u32 w, u32 h);
/* a 32x1 row of a Z buffer read without waiting (Vulkan only; gs.c gs_rowread):
   returns the scale used (>0) if a read was queued for owner, 0 if the caller must
   take the waiting path (OpenGL, no GPU target, CPU-written columns, still busy) */
int vkd_read_depth_async(dtex, int, int, int, int, void *, int); const void *vkd_async_peek(void *, int); void vkd_async_release(void *, int);
int gsgl_row_depth_async(u32 zbp, u32 zbw, u32 zpsm, u32 x, u32 y, void *owner) {
    if (!g_vkdev || !is_z_psm(zpsm)) return 0;
    gsgl_flush();
    target *t = 0; ztarget *z = 0;
    for (int i = 0; i < NT && !t; i++) if (tg[i].used && tg[i].ztex && tg[i].zbp == zbp && tg[i].w == zbw * 64) t = &tg[i];
    if (!t) return 0;
    for (int i = 0; i < 16; i++) if (zt[i].used && zt[i].tex == t->ztex) z = &zt[i];
    if (!z || y >= TH || x + 32 > t->w) return 0;
    for (u32 c = x; c < x + 32; c++) if (z->local[c]) return 0;   /* local memory holds these: the waiting path syncs them */
    return vkd_read_depth_async(t->ztex, (int)(x * S), (int)(y * S), (int)(32 * S), S, owner, 0) ? S : 0;
}
/* 1 and out filled (Z as gsgl_sync_z stores it) once the read for owner landed;
   -1 if it never will (its submit failed); 0 not yet */
int vkd_async_lost(void *, int);
int gsgl_row_depth_poll(void *owner, int s, u32 out[32]) {
    const float *d = vkd_async_peek(owner, 0);
    if (!d) { if (vkd_async_lost(owner, 0)) { vkd_async_release(owner, 0); return -1; } return 0; }
    for (u32 xx = 0; xx < 32; xx++) {
        double v = (double)d[xx * (u32)s] * 4294967296.0;
        out[xx] = v <= 0 ? 0 : v >= 4294967295.0 ? 0xffffffffu : (u32)(v + 0.5);
    }
    vkd_async_release(owner, 0);
    return 1;
}
void gsgl_sync_z(u32 zbp, u32 zbw, u32 zpsm, u32 x, u32 y, u32 w, u32 h) {
    u64 _c = __rdtsc(); gsgl_sync_z_(zbp, zbw, zpsm, x, y, w, h); g_tw[3] += __rdtsc() - _c;
}
static void gsgl_sync_z_(u32 zbp, u32 zbw, u32 zpsm, u32 x, u32 y, u32 w, u32 h) {
    if (!is_z_psm(zpsm) || !w || !h) return;
    gsgl_flush();
    target *t = 0; ztarget *z = 0;
    for (int i = 0; i < NT && !t; i++) if (tg[i].used && tg[i].ztex && tg[i].zbp == zbp && tg[i].w == zbw * 64) t = &tg[i];
    if (!t) return;
    for (int i = 0; i < 16; i++) if (zt[i].used && zt[i].tex == t->ztex) z = &zt[i];
    if (!z || y >= TH) return;
    if (x + w > t->w) w = x < t->w ? t->w - x : 0;
    if (y + h > TH) h = TH - y;
    for (u32 c0 = x; c0 < x + w; ) {
        if (z->local[c0]) { c0++; continue; }
        u32 c1 = c0; while (c1 < x + w && !z->local[c1]) c1++;
        u32 n = c1 - c0;
        float *d = malloc((size_t)n * S * h * S * sizeof(float)); u32 *row = malloc((size_t)n * 4);
        if (d && row) {
            dev_read_depth(t->tex, t->ztex, (int)(c0 * S), (int)(y * S), (int)(n * S), (int)(h * S), d);
            for (u32 yy = 0; yy < h; yy++) {
                const float *src = d + (size_t)yy * S * n * S;
                for (u32 xx = 0; xx < n; xx++) {
                    double v = (double)src[xx * S] * 4294967296.0;
                    u32 q = v <= 0 ? 0 : v >= 4294967295.0 ? 0xffffffffu : (u32)(v + 0.5);
                    row[xx] = q;   /* vertex Z is Z / 2^32 for every Z format (gs.c) */
                }
                gs_write_row(zpsm, zbp, zbw, c0, y + yy, n, row);
            }
            u32 b0, b1; gs_rect_blocks(zpsm, zbp, zbw, c0, y, n, h, &b0, &b1); bump_blocks(b0, b1);
        }
        free(d); free(row);
        c0 = c1;
    }
}

void gsgl_vram_written(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 w, u32 h) {
    gsgl_flush();
    if (is_z_psm(psm))
        for (int i = 0; i < 16; i++) if (zt[i].used && zt[i].zbp == bp && zt[i].w == bw * 64 && x < 2048)
            memset(zt[i].local + x, 1, x + w > 2048 ? 2048 - x : w);
    u32 b0, b1; gs_rect_blocks(psm, bp, bw, x, y, w, h, &b0, &b1);
    bump_blocks(b0, b1);
    for (int i = 0; i < NT; i++) {
        target *t = &tg[i];
        if (!t->used || !overlaps(t, b0, b1)) continue;
        if (t->fbw == bw && compat(t->psm, psm)) {
            if (bp == t->fbp) target_upload(t, x, y, w, h);
            else {
                u32 row = 32 * ppr_of(bw), ph = page_h(t->psm);
                u32 r0 = b0 > t->fbp ? (b0 - t->fbp) / row * ph : 0, r1 = (b1 - t->fbp) / row * ph + ph;
                if (r1 > t->hmax) r1 = t->hmax;
                if (r1 > r0) target_upload(t, 0, r0, t->w, r1 - r0);
            }
        } else {
            /* rows under the write were synced before it (clean); write back the rest */
            target_download(t);
            target_free(t);
        }
    }
}

/* ---- presentation ------------------------------------------------------------- */
static const char *shot_dir; static int shot_every = 30; static u64 shot_frame, shot_from, shot_to = ~0ull;
static void write_shot(const u32 *pix, u32 w, u32 h) {
    char name[512];
    snprintf(name, sizeof name, "%s/gs_%05llu_%ux%u.ppm", shot_dir, (unsigned long long)shot_frame, w, h);
    FILE *f = fopen(name, "wb");
    if (!f) { static int once; if (!once++) LOG("gs: cannot write screenshot %s\n", name); return; }
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (u32 i = 0; i < w * h; i++) { u8 c[3] = { (u8)pix[i], (u8)(pix[i] >> 8), (u8)(pix[i] >> 16) }; fwrite(c, 1, 3, f); }
    fclose(f);
}

/* GS_FRAME_TIMES=1 (debug): per presented frame, the GPU time (timer queries,
 * read 4 frames later), the graphics thread's busy time between swaps (minus
 * its idle sleeps) and the swap wait; counts and worst values at exit, frames
 * over 16 ms logged with --log-frames. */
#define GL_TIME_ELAPSED 0x88BF
#define GL_QUERY_RESULT 0x8866
static int ftimes;
static GLuint fq_ids[4]; static int fq_n, fq_open;
static u64 ft_last_swap_end, ft_idle_at_swap;
static u64 ft_n, ft_nb, ft_gpu12, ft_gpu16, ft_busy12, ft_busy16, ft_swap8;
static double ft_gpu_max, ft_busy_max, ft_swap_max, ft_gpu_sum, ft_busy_sum;
static double qpc_ms(u64 t) { static double f; if (!f) { LARGE_INTEGER q; QueryPerformanceFrequency(&q); f = (double)q.QuadPart; } return (double)t * 1000.0 / f; }
static void ftimes_before_swap(u64 now) {
    extern u64 g_gst_idle_ticks; extern int g_log_frames;
    if (fq_open) { glEndQuery(GL_TIME_ELAPSED); fq_open = 0; }
    if (!ft_last_swap_end || g_frame < 600) return;
    double busy = qpc_ms(now - ft_last_swap_end - (g_gst_idle_ticks - ft_idle_at_swap));
    ft_nb++; ft_busy_sum += busy;
    if (busy > 12) ft_busy12++; if (busy > 16) ft_busy16++; if (busy > ft_busy_max) ft_busy_max = busy;
    if (g_log_frames && busy > 16 && log_frames_ok()) LOG("frames: graphics thread busy %.1f ms at frame %llu\n", busy, (unsigned long long)g_frame);
}
static u64 ft_cyc0, ft_cyc1, ft_cyc_frames, ft_vcyc0, ft_vcyc1, ft_wall0, ft_wall1;   /* graphics thread CPU cycles (QueryThreadCycleTime) from frame 6500 */
static void ftimes_after_swap(u64 t0, u64 t1) {
    if (g_frame >= 6500) {
        extern HANDLE g_gst_vu_thread;   /* split graphics threads: the VU stage's cycles too */
        ULONG64 c, cv = 0; QueryThreadCycleTime(GetCurrentThread(), &c);
        if (g_gst_vu_thread) QueryThreadCycleTime(g_gst_vu_thread, &cv);
        if (!ft_cyc0) { ft_cyc0 = c; ft_vcyc0 = cv; ft_wall0 = t1; } else { ft_cyc1 = c; ft_vcyc1 = cv; ft_wall1 = t1; ft_cyc_frames++; }
    }
    extern u64 g_gst_idle_ticks; extern int g_log_frames;
    if (!fq_ids[0]) glGenQueries(4, fq_ids);
    double sw = qpc_ms(t1 - t0);
    if (g_frame >= 600) { if (sw > 8) ft_swap8++; if (sw > ft_swap_max) ft_swap_max = sw; }
    if (fq_n >= 4) {   /* the query issued 4 frames ago */
        unsigned long long ns = 0; glGetQueryObjectui64v(fq_ids[fq_n & 3], GL_QUERY_RESULT, &ns);
        double g = (double)ns / 1e6;
        if (g_frame >= 600) {
            ft_n++; ft_gpu_sum += g;
            if (g > 12) ft_gpu12++; if (g > 16) ft_gpu16++; if (g > ft_gpu_max) ft_gpu_max = g;
            if (g_log_frames && g > 16 && log_frames_ok()) LOG("frames: GPU %.1f ms for a frame before %llu\n", g, (unsigned long long)g_frame);
        }
    }
    glBeginQuery(GL_TIME_ELAPSED, fq_ids[fq_n & 3]); fq_open = 1; fq_n++;
    ft_last_swap_end = t1; ft_idle_at_swap = g_gst_idle_ticks;
}
static void ftimes_report(void) {
    if (!ft_n || !ft_nb) return;
    {   extern u64 g_ft_kind[8]; static const char *nm[6] = { "vif1+vu1", "gif", "vu1 start", "present", "flush", "other" };
        if (ft_cyc_frames) LOG("gs: graphics thread %.2f Mcycles per frame from frame 6500\n", (double)(ft_cyc1 - ft_cyc0) / ft_cyc_frames / 1e6);
        if (ft_cyc_frames) LOG("gs: %.3f ms wall time per presented frame from frame 6500 (with --turbo: the pipeline's speed)\n", qpc_ms(ft_wall1 - ft_wall0) / ft_cyc_frames);
        if (ft_cyc_frames && ft_vcyc1) LOG("gs: VU stage %.2f Mcycles per frame from frame 6500 (the line above is the GS stage)\n", (double)(ft_vcyc1 - ft_vcyc0) / ft_cyc_frames / 1e6);
        LOG("gs: graphics thread ms per frame (whole run):");
        for (int k = 0; k < 6; k++) LOG(" %s %.2f", nm[k], qpc_ms(g_ft_kind[k]) / (double)fq_n);
        LOG("\n"); }
    LOG("gs: frame times (from frame 600): GPU avg %.1f ms, %llu over 12, %llu over 16, worst %.1f; "
        "graphics thread busy avg %.1f ms, %llu over 12, %llu over 16, worst %.1f; swap waits %llu over 8 ms, worst %.1f\n",
        ft_gpu_sum / ft_n, (unsigned long long)ft_gpu12, (unsigned long long)ft_gpu16, ft_gpu_max,
        ft_busy_sum / ft_nb, (unsigned long long)ft_busy12, (unsigned long long)ft_busy16, ft_busy_max,
        (unsigned long long)ft_swap8, ft_swap_max);
}

static void present_rect_(u32 fbp, u32 fbw, u32 psm, u32 dbx, u32 dby, u32 w, u32 h);
void gsgl_present_rect(u32 fbp, u32 fbw, u32 psm, u32 dbx, u32 dby, u32 w, u32 h) {
    if (ft_from == ~0ull) ft_from = getenv("FT_FROM") ? strtoull(getenv("FT_FROM"), 0, 10) : 0;
    if (g_frame == ft_from) { memset(g_tw, 0, sizeof g_tw); ft_tex = ft_state = ft_draw = ft_present = n_selfcopy = 0; ft_from_cyc = __rdtsc(); }
    u64 c = __rdtsc(); present_rect_(fbp, fbw, psm, dbx, dby, w, h); ft_present += __rdtsc() - c;
    texpack_frame();
    { int ws_active(void); frame_ws = ws_active(); }   /* the next frame's shape */
}
/* a new internal resolution (in-game menu): every target gives its drawing back
 * to GS memory and goes, depth buffers too; they come back at the new scale
 * from memory as the game draws (one frame at PS2 detail) */
static void apply_scale(int s) {
    gsgl_flush();
    for (int i = 0; i < NT; i++) if (tg[i].used) { target_download(&tg[i]); target_free(&tg[i]); }
    for (int i = 0; i < 16; i++) if (zt[i].used) { dev_tex_free(zt[i].tex); memset(&zt[i], 0, sizeof zt[i]); }
    LOG("gs: 3D resolution %dx -> %dx\n", S, s);
    S = s;
}

/* FSR 1 upscales: it draws where the picture grows in height and is not shrunk by half or more in width; else Smooth */
static int fsr_applies(float in_w, float in_h, int out_w, int out_h) { return out_h > in_h && in_w < 1.5f * out_w; }

/* The smallest internal resolution that gives the picture on screen at least one rendered pixel per screen pixel.
 * The display is 512 x 224 GS pixels, so the lines decide: 1440 lines of picture need 7x, 960 need 5x. */
static int match_scale(int cw, int ch) {
    int ws_active(void); void ws_aspect(int, int *, int *);
    int an, ad; ws_aspect(frame_shape(), &an, &ad);
    int vw = cw, vh = cw * ad / an;
    if (vh > ch) { vh = ch; vw = ch * an / ad; }
    if (g_cfg.stretch) { vw = cw; vh = ch; }
    int sx = (vw + 511) / 512, sy = (vh + 223) / 224, s = sx > sy ? sx : sy;
    return s < 1 ? 1 : s > SCALE_MAX ? SCALE_MAX : s;
}

/* the in-game menu over the whole window (menu.c draws the picture, at the window's size) */
void menu_size(int cw, int ch, int *w, int *h); void menu_render(u32 *pix, int w, int h); int menu_version(void);
/* its texture, drawn again when the menu or the window's size changed; 0 = none yet */
static dtex menu_texture(int cw, int ch) {
    static dtex mt; static int mver = -1, mw, mh;
    int w, h; menu_size(cw, ch, &w, &h);
    if (!mt || w != mw || h != mh) {
        dtex t = dev_tex_new(w, h, DF_RGBA8);
        if (t) { if (mt) dev_tex_free(mt); mt = t; mw = w; mh = h; mver = -1; }   /* no memory for it: the old one, stretched */
    }
    if (mt && menu_version() != mver) {
        u32 *pix = malloc((size_t)mw * mh * 4);
        if (pix) { mver = menu_version(); menu_render(pix, mw, mh); dev_tex_upload(mt, 0, 0, mw, mh, pix); free(pix); }
    }
    return mver >= 0 ? mt : 0;   /* not before its first upload */
}
static void menu_overlay(int cw, int ch) {
    if (cw <= 0 || ch <= 0) return;
    dtex mt = menu_texture(cw, ch);
    if (!mt) return;
    glViewport(0, 0, cw, ch);
    cglEnable(GL_BLEND);   /* batches leave their own equation (subtract, dual-source): set all of it */
    cglBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    cglBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);   /* window alpha stays opaque */
    cglUseProgram(cprog);
    cglActiveTexture(GL_TEXTURE0); cglBindTexture(GL_TEXTURE_2D, mt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glUniform4f(cu_dst, -1, 1, 1, -1);
    glUniform4f(cu_src, 0, 0, 1, 1);
    glUniform1i(cu_alpha1, 0);
    cglBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    cglDisable(GL_BLEND);
}

static void present_rect_(u32 fbp, u32 fbw, u32 psm, u32 dbx, u32 dby, u32 w, u32 h) {
    {
        int s = want;
        if (s == SCALE_MATCH) {
            RECT mr = { 0 };
            if (shown && wnd) GetClientRect(wnd, &mr);
            s = mr.right > 0 && mr.bottom > 0 ? match_scale(mr.right, mr.bottom - gsgl_extra_row()) : S;   /* no window, minimised: stays */
        }
        if (s > max_scale()) s = max_scale();
        if (s != S) apply_scale(s);
    }
    gsgl_flush();
    async_issue_all();   /* this frame's texture-read rows: read back without waiting, used next frame */
    shot_frame++;
    int shot = shot_dir && shot_frame % shot_every == 0 && g_frame >= shot_from && g_frame <= shot_to;
    GLuint src = 0; float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
    if (fbw && w && h && w <= 2048 && h <= 2048) {
        u32 yoff = 0;
        target *t = is_color_psm(psm) ? find_target(fbp, fbw, psm, &yoff) : 0;
        if (!t && handoff_on() && is_color_psm(psm)) {
            /* the displayed pages may sit in a target of another width (WRC draws its
               256-wide picture last): hand them to a target of the display's layout */
            u32 b0, b1; gs_rect_blocks(psm, fbp, fbw, dbx, dby, w, h, &b0, &b1);
            for (int i = 0; i < NT; i++)
                if (tg[i].used && tg[i].dirty && overlaps(&tg[i], b0, b1) && handoff_ok(&tg[i], fbp, fbw, psm)) {
                    t = target_create(fbp, fbw, psm, dby + h); yoff = 0; break;
                }
        }
        if (t) {
            src = t->tex;
            shown_w = w; shown_h = h;
            u0 = (float)dbx / t->w; u1 = (float)(dbx + w) / t->w;
            v0 = (float)(dby + yoff) / TH; v1 = (float)(dby + yoff + h) / TH;
            if (shot) {
                u32 *pix = malloc((size_t)w * h * 4);
                target_read(t, dbx, dby + yoff, w, h, pix);
                write_shot(pix, w, h); free(pix);
                /* GS_SHOT_TARGET=<fbp hex>: also shoot that target, taken as a 512x224 PSMCT16S buffer of FBW 8 (the shadow mask) */
                const char *e = getenv("GS_SHOT_TARGET");
                u32 oy = 0; target *o = e ? find_target((u32)strtoul(e, 0, 16), 8, PSMCT16S, &oy) : 0;
                if (o) { pix = malloc((size_t)512 * 224 * 4); target_read(o, 0, oy, 512, 224, pix); shot_frame++; write_shot(pix, 512, 224); shot_frame--; free(pix); }
            }
        } else {
            u32 *pix = malloc((size_t)w * h * 4);
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w; x++) {
                    u32 v = gs_read_pixel(psm, fbp, fbw, dbx + x, dby + y);
                    if (psm == PSMCT16 || psm == PSMCT16S)
                        v = ((v & 31) << 3) | (((v >> 5) & 31) << 11) | (((v >> 10) & 31) << 19);
                    pix[y * w + x] = v | 0xff000000u;
                }
            if (g_vkdev) {
                static dtex vst; static u32 vst_w, vst_h;
                if (!vst || vst_w != w || vst_h != h) { if (vst) dev_tex_free(vst); vst = dev_tex_new((int)w, (int)h, DF_RGBA8); vst_w = w; vst_h = h; }
                dev_tex_upload(vst, 0, 0, (int)w, (int)h, pix);
                src = vst; u1 = 1; v1 = 1;
            } else {
                stage_ensure(w, h);
                cglBindTexture(GL_TEXTURE_2D, stage_tex);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pix);
                src = stage_tex; u1 = (float)w / stage_w; v1 = (float)h / stage_h;
            }
            if (shot) write_shot(pix, w, h);
            free(pix);
        }
    }
    if (!shown) { if (g_vkdev) vkd_end_frame(); return; }
    RECT cr; GetClientRect(wnd, &cr);
    int cw = cr.right, ch = cr.bottom, ex = ch > 1 ? gsgl_extra_row() : 0, ph = ch - ex;   /* the picture's rows: ph, above ex */
    if (g_vkdev) {
        int ws_active(void); void ws_aspect(int, int *, int *);
        int an, ad; ws_aspect(frame_shape(), &an, &ad);
        int vw = cw, vh = cw * ad / an;
        if (vh > ph) { vh = ph; vw = ph * an / ad; }
        if (g_cfg.stretch) { vw = cw; vh = ph; }
        extern volatile int g_menu_visible;
        dtex menu_tex = g_menu_visible && cw > 0 && ch > 0 ? menu_texture(cw, ch) : 0;
        static const float mrect[4] = { -1, -1, 1, 1 };   /* the whole window; Vulkan NDC: y down */
        if (frames_since_check++ % 120 == 0 || vsync_recheck) { vsync_recheck = 0; choose_vsync(); }
        LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
        vkd_present(src, u0, v0, u1, v1, cw, ch, (cw - vw) / 2, ex + (ph - vh) / 2, vw, vh, g_cfg.filter, vsync_interval > 0 ? vsync_interval : 1, menu_tex, mrect);
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
        swap_wait_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
        static LARGE_INTEGER last; static int have_last;
        extern volatile int g_menu_open;
        int menu = g_menu_open;
        if (menu) have_last = -1;
        else if (have_last > 0 && g_frame > 60) {
            double gap = (double)(t1.QuadPart - last.QuadPart) * 1000.0 / fq.QuadPart;
            n_presents++;
            if (gap > 20) { n_present_gaps++; if (g_frame > 6600) n_present_gaps_late++; extern int g_log_frames; if (g_log_frames && log_frames_ok()) LOG("frames: present gap %.1f ms at frame %llu\n", gap, (unsigned long long)g_frame); }
            if (gap > present_gap_max && g_frame > 6600) present_gap_max = gap;
        }
        if (!menu) have_last = 1;
        last = t1;
        return;
    }
    if (vkmode && (cw <= 0 || ch <= 0)) return;   /* minimised */
    static GLuint vk_fbo, vk_tex; static int vk_w, vk_h;
    if (vkmode && (cw != vk_w || ch != vk_h)) {
        if (vk_tex) cglDeleteTextures(1, &vk_tex);
        if (!vk_fbo) glGenFramebuffers(1, &vk_fbo);
        vk_tex = new_tex(cw, ch, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE); vk_w = cw; vk_h = ch;
        glBindFramebuffer(GL_FRAMEBUFFER, vk_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, vk_tex, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, vkmode ? vk_fbo : 0);
    glViewport(0, 0, cw, ch);
    cglDisable(GL_SCISSOR_TEST); cglDisable(GL_BLEND); cglDisable(GL_DEPTH_TEST);
    cglColorMask(1, 1, 1, 1);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    if (src) {
        int ws_active(void); void ws_aspect(int, int *, int *);
        int an, ad; ws_aspect(frame_shape(), &an, &ad);   /* the shape the cameras were made for; once: the EE thread may change it */
        int vw = cw, vh = cw * ad / an;
        if (vh > ph) { vh = ph; vw = ph * an / ad; }
        if (g_cfg.stretch) { vw = cw; vh = ph; }
        glViewport((cw - vw) / 2, ex + (ph - vh) / 2, vw, vh);
        cglUseProgram(cprog);
        cglActiveTexture(GL_TEXTURE0);
        cglBindTexture(GL_TEXTURE_2D, src);
        int filter = g_cfg.filter;                /* once: the menu may change it meanwhile */
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter == FILTER_NEAREST ? GL_NEAREST : GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter == FILTER_NEAREST ? GL_NEAREST : GL_LINEAR);
        static int bil = -1; if (bil < 0) bil = getenv("GS_PRESENT_BILINEAR") != 0;   /* old filter, for comparison */
        int fsr = 0;
        if (filter == FILTER_FSR && !bil) {       /* FSR 1 where the picture is enlarged; else as Smooth */
            GLint tw = 0, th = 0;
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
            static GLuint ft, ffbo; static int fw, fh, fbad;
            if (eprog && vw > 0 && vh > 0 && fsr_applies((u1 - u0) * tw, (v1 - v0) * th, vw, vh)) {
                if (!ft || fw != vw || fh != vh) {
                    if (ft) cglDeleteTextures(1, &ft);
                    ft = new_tex(vw, vh, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE); fw = vw; fh = vh;
                    if (!ffbo) glGenFramebuffers(1, &ffbo);
                    glBindFramebuffer(GL_FRAMEBUFFER, ffbo);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ft, 0);
                    fbad = glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE;
                }
                if (fbad) { glBindFramebuffer(GL_FRAMEBUFFER, vkmode ? vk_fbo : 0); cglBindTexture(GL_TEXTURE_2D, src); filter = FILTER_SMOOTH; goto no_fsr; }
                glBindFramebuffer(GL_FRAMEBUFFER, ffbo);
                glViewport(0, 0, vw, vh);
                cglUseProgram(eprog);
                glUniform4f(eu_dst, -1, -1, 1, 1);           /* rows as the source has them */
                glUniform4f(eu_src, u0, v0, u1, v1);
                cglBindTexture(GL_TEXTURE_2D, src);
                cglBindVertexArray(vao);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                glBindFramebuffer(GL_FRAMEBUFFER, vkmode ? vk_fbo : 0);
                glViewport((cw - vw) / 2, ex + (ph - vh) / 2, vw, vh);
                cglBindTexture(GL_TEXTURE_2D, ft);
                fsr = 1;
            } else filter = FILTER_SMOOTH;
          no_fsr:;
        }
        GLuint fprog = bil ? 0 : filter == FILTER_SMOOTH ? pprog : filter == FILTER_SHARP ? sprog : 0;   /* else one tap */
        if (fsr) {                                /* sharpen the upscaled image into the window */
            cglUseProgram(rprog);
            glUniform4f(ru_dst, -1, 1, 1, -1);
            glUniform4f(ru_src, 0, 0, 1, 1);
        } else if (fprog) {                       /* area (supersampling) or sharp bilinear */
            cglUseProgram(fprog);
            glUniform4f(filter == FILTER_SHARP ? su_dst : pu_dst, -1, 1, 1, -1);
            glUniform4f(filter == FILTER_SHARP ? su_src : pu_src, u0, v0, u1, v1);
        } else {
            glUniform4f(cu_dst, -1, 1, 1, -1);       /* GS row 0 at the top */
            glUniform4f(cu_src, u0, v0, u1, v1);
            glUniform1i(cu_alpha1, 1);
        }
        cglBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        if (fsr) cglBindTexture(GL_TEXTURE_2D, src);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    if (cw > 0 && ch > 0 && InterlockedExchange(&g_shot_request, 0)) {   /* the screenshot key (screenshot.c), OpenGL: before the menu */
        u32 *pix = malloc((size_t)cw * ph * 4);
        if (pix) { glReadPixels(0, ex, cw, ph, GL_RGBA, GL_UNSIGNED_BYTE, pix); screenshot_save(pix, cw, ph, 0, 1); }
    }
    { extern volatile int g_menu_visible; if (g_menu_visible) menu_overlay(cw, ch); }   /* in-game menu (menu.c) */
    {   /* GS_SHOT_WINDOW=1: with GS_SHOT, also save the presented window (debugging the present filter) */
        static int ww = -1; if (ww < 0) ww = getenv("GS_SHOT_WINDOW") != 0;
        if (ww && shot && cw > 0 && ch > 0) {
            u32 *pix = malloc((size_t)cw * ch * 4), *flip = malloc((size_t)cw * ch * 4);
            glReadPixels(0, 0, cw, ch, GL_RGBA, GL_UNSIGNED_BYTE, pix);
            for (int y = 0; y < ch; y++) memcpy(flip + (size_t)y * cw, pix + (size_t)(ch - 1 - y) * cw, (size_t)cw * 4);
            shot_frame += 2; write_shot(flip, (u32)cw, (u32)ch); shot_frame -= 2;
            free(pix); free(flip);
        }
    }
    if (frames_since_check++ % 120 == 0 || vsync_recheck) { vsync_recheck = 0; choose_vsync(); }
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
    if (ftimes) ftimes_before_swap((u64)t0.QuadPart);
    if (vkmode) {
        static u32 *vk_pix; static size_t vk_cap;
        size_t need = (size_t)cw * ch * 4;
        if (need > vk_cap) { free(vk_pix); vk_pix = malloc(need); vk_cap = vk_pix ? need : 0; }
        if (vk_pix) {
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(0, 0, cw, ch, GL_RGBA, GL_UNSIGNED_BYTE, vk_pix);
            gsvk_present_pixels(vk_pix, cw, ch, vsync_interval > 0 ? vsync_interval : 1);
        }
    } else SwapBuffers(dc);
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
    if (ftimes) ftimes_after_swap((u64)t0.QuadPart, (u64)t1.QuadPart);
    swap_wait_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart;
    {   /* time between presents as the screen gets them: a gap over 20 ms is a frame shown twice */
        static LARGE_INTEGER last; static int have;
        extern volatile int g_menu_open;
        int menu = g_menu_open;                   /* once: it may close meanwhile */
        if (menu) have = -1;             /* the in-game menu's presents are not frames, nor the gap after it */
        else if (have > 0 && g_frame > 60) {
            double gap = (double)(t1.QuadPart - last.QuadPart) * 1000.0 / fq.QuadPart;
            n_presents++;
            if (gap > 20) {
                n_present_gaps++; if (g_frame > 6600) n_present_gaps_late++;
                extern int g_log_frames;
                if (g_log_frames && log_frames_ok()) LOG("frames: present gap %.1f ms at frame %llu\n", gap, (unsigned long long)g_frame);
            }
            if (gap > present_gap_max && g_frame > 6600) present_gap_max = gap;
        }
        if (!menu) have = 1;
        last = t1;
    }
}

/* Frame pacing by the display. With vsync off the game paced itself to the
 * PS2's 59.94 Hz while a 60 Hz monitor scans out at 60.00: the two drift, and
 * every ~16 s a frame is shown twice or skipped, plus uneven frame timing.
 * If the window's monitor runs at 60 Hz (or 120/180/240 Hz), swap with
 * interval 1 and let SwapBuffers pace the game (pace() in kernel.c
 * then does not sleep). Other refresh rates, a hidden window, turbo or
 * NO_VSYNC=1 keep the timer pacing with vsync off. Checked again every 120
 * presents, so moving the window to another monitor switches mode.
 * One picture a frame, also at 120/180/240 Hz: with 2, 3 or 4 the monitor sets the
 * game's speed, a missed refresh is never caught up, and the misses add up until the
 * sound runs dry (issue 3, OpenGL; G-Sync's limit of ~224 of 240 pictures a second
 * did it all the time). With one, the timer catches up. */
static int display_hz(void) {
    HMONITOR m = MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXA mi; mi.cbSize = sizeof mi;
    if (!GetMonitorInfoA(m, (MONITORINFO *)&mi)) return 0;
    DEVMODEA dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    if (!EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) return 0;
    return (int)dm.dmDisplayFrequency;
}
static void choose_vsync(void) {
    static int env_off = -1;
    if (env_off < 0) env_off = getenv("NO_VSYNC") != 0;
    int no_vsync = env_off || !g_cfg.vsync;   /* g_cfg.vsync: the in-game menu may change it */
    int want = 0, hz = shown ? display_hz() : 0;
    if (shown && !g_turbo && !no_vsync && (swap_interval_fn || g_vkdev))
        for (int k = 1; k <= 4; k++) if (hz >= 59 * k && hz <= 61 * k) want = 1;
    if (want != vsync_interval) {
        if (vkmode || g_vkdev) gsvk_set_vsync(want > 0); else swap_interval_fn(want);
        vsync_interval = want;
        LOG("gs: %s (display %d Hz)\n", want ? "frames paced by vsync" : "vsync off, timer pacing", hz);
    }
}
int gsgl_vsync_paced(void) { return vsync_interval > 0; }
/* the graphics thread (gsthread.c) takes the context over from the EE thread */
void gsgl_unbind_context(void) { if (!g_vkdev) wglMakeCurrent(NULL, NULL); }
void gsgl_bind_context(void) { if (g_vkdev) return; if (!wglMakeCurrent(dc, glrc)) LOG("gs: cannot make the GL context current on the graphics thread\n");  cgl_reset(); }
double gsgl_swap_wait_ms(void) { return swap_wait_ms; }

void gsgl_stats(void) {
    { void vkd_stats(void); vkd_stats(); }
    LOG("gs: %llu batches, %llu vertices, %llu targets made, %llu downloads (%llu page rows), %llu texture decodes (%llu skipped: same bytes), %llu batches off screen\n",
        (unsigned long long)n_batches, (unsigned long long)n_draw_verts, (unsigned long long)n_targets_made,
        (unsigned long long)n_downloads, (unsigned long long)n_dl_rows, (unsigned long long)n_decodes,
        (unsigned long long)n_same_content, (unsigned long long)n_culled);
    LOG("gs: %llu depth->colour passes (depth fog), %llu blends with destination alpha read from a copy\n", (unsigned long long)n_z2a, (unsigned long long)n_ad_copies);
    LOG("gs: %llu pages handed over on the GPU between targets, %llu page rows read back for it%s\n",
        (unsigned long long)n_handoff_pages, (unsigned long long)n_handoff_rows_dl, handoff_on() ? "" : " (GS_HANDOFF=0)");
    LOG("gs: %llu texture reads used an earlier write-back, %llu async read-backs\n", (unsigned long long)n_sync_skipped, (unsigned long long)n_async_reads);
    LOG("gs: %llu mipmapped batches, %llu of them never reach level 0 (not decoded)\n", (unsigned long long)n_mip_batches, (unsigned long long)n_mip_skip0);
    if (n_presents) LOG("gs: %llu presents, %llu gaps over 20 ms (%llu after frame 6600, longest %.1f ms there)\n",
        (unsigned long long)n_presents, (unsigned long long)n_present_gaps, (unsigned long long)n_present_gaps_late, present_gap_max);
    if (ft_from_cyc) {
        double all = (double)(__rdtsc() - ft_from_cyc);
        LOG("gs: whole run: read-backs %.1f%%, target uploads %.1f%%, VBO puts %.1f%%, Z read-backs %.1f%%, async maps %.1f%%, flushes %.1f%% of FT_FROM wall cycles\n",
            100 * g_tw[0] / all, 100 * g_tw[1] / all, 100 * g_tw[2] / all, 100 * g_tw[3] / all, 100 * g_tw[4] / all, 100 * g_tw[5] / all);
        LOG("gs: since FT_FROM: texture %.1f%%, state %.1f%%, draw %.1f%%, present %.1f%% of wall cycles; %llu self-copies\n",
            100 * ft_tex / all, 100 * ft_state / all, 100 * ft_draw / all, 100 * ft_present / all, (unsigned long long)n_selfcopy);
    }
}

/* ---- start-up ------------------------------------------------------------------- */
int gsgl_init(int show_window, int scale) {
    {   /* GS_RENDERER=vulkan: the Vulkan device and self-test (gs_vk.c); with a window, Vulkan shows the picture */
        const char *e = getenv("GS_RENDERER");
        if (((e && !strcmp(e, "vulkan")) || (!e && g_cfg.vulkan)) && gsvk_init() && !vkd_init()) LOG("vk: the device cannot draw; OpenGL draws\n");
    }
    want = scale == SCALE_MATCH ? SCALE_MATCH : scale < 1 ? 1 : scale > SCALE_MAX ? SCALE_MAX : scale;
    S = want == SCALE_MATCH ? 2 : want;   /* match: set at the first present with a window */
    shown = show_window;
    shot_dir = getenv("GS_SHOT");
    if (getenv("GS_SHOT_EVERY")) shot_every = atoi(getenv("GS_SHOT_EVERY"));
    if (shot_every < 1) shot_every = 1;
    if (getenv("GS_FRAME_TIMES")) { extern int g_ft_on; ftimes = 1; g_ft_on = 1; atexit(ftimes_report); }
    /* GS_SHOT_FROM / GS_SHOT_TO=<frame>: only shoot inside that frame range */
    if (getenv("GS_SHOT_FROM")) shot_from = strtoull(getenv("GS_SHOT_FROM"), 0, 10);
    if (getenv("GS_SHOT_TO")) shot_to = strtoull(getenv("GS_SHOT_TO"), 0, 10);

    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "tenchurecomp"; wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.style = CS_OWNDC;
    RegisterClassA(&wc);
    EnumDisplayMonitors(NULL, NULL, mon_cb, 0);
    {
        const char *names[16]; int prim[16], wide[16], how = 0;
        for (int i = 0; i < nmons; i++) {
            names[i] = mons[i].name; prim[i] = mons[i].primary; wide[i] = mons[i].w == 3440 && mons[i].h == 1440;
            monitor_key(i + 1, names, i, mons[i].key, sizeof mons[i].key);
            LOG("gs: monitor %d: %s (%s, %dx%d%s)\n", i + 1, mons[i].name, mons[i].dev, mons[i].w, mons[i].h, mons[i].primary ? ", primary" : "");
        }
        /* GS_PRIMARY_MONITOR (debug, start-up only): the primary monitor, as before */
        int k = monitor_choose(nmons, names, prim, wide, getenv("GS_PRIMARY_MONITOR") ? "primary" : g_cfg.monitor, &how);
        int listed_primary = 0;
        for (int i = 0; i < nmons; i++) listed_primary |= prim[i];
        if ((how == 1 || how == 3) && !listed_primary && prim_found) {   /* the primary one is past the 16 listed */
            mon_rect = prim_rect; mon_found = 1; memcpy(mon_name, prim_name, sizeof mon_name);
        } else if (k >= 0) {
            mon_rect = mons[k].work; mon_found = 1 + (how == 0 && wide[k]);
            snprintf(mon_name, sizeof mon_name, "%s", mons[k].name);
        }
        if (how == 3) LOG("gs: monitor \"%s\" is not connected: the primary one is used\n", g_cfg.monitor);
    }
    if (!mon_found && prim_found) { mon_rect = prim_rect; mon_found = 1; memcpy(mon_name, prim_name, sizeof mon_name); }
    /* a size in the settings is in pixels; the default one grows with the monitor's scaling */
    int dpi = mon_found ? mon_dpi(&mon_rect) : 96;
    RECT r = { 0, 0, g_cfg.window_w ? g_cfg.window_w : 1280 * dpi / 96, g_cfg.window_h ? g_cfg.window_h : (g_cfg.widescreen ? 720 : 960) * dpi / 96 };
    outer_rect(&r, dpi);
    int ww = r.right - r.left, wh = r.bottom - r.top, x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (dpi != 96) LOG("gs: Windows scaling %d%% on this monitor\n", dpi * 100 / 96);
    if (mon_found) {
        int mw = mon_rect.right - mon_rect.left, mh = mon_rect.bottom - mon_rect.top;
        if (wh > mh) { ww = ww * mh / wh; wh = mh; }
        if (ww > mw) { wh = wh * mw / ww; ww = mw; }   /* a portrait monitor */
        x = mon_rect.left + (mw - ww) / 2; y = mon_rect.top + (mh - wh) / 2;
    }
    const char *app_version(void);   /* menu.c: version.txt (the launcher writes it), else "development build" */
    char title[96]; snprintf(title, sizeof title, "Tenchu: Fatal Shadows - %s", app_version());
    wnd = CreateWindowA("tenchurecomp", title, WS_OVERLAPPEDWINDOW | (shown ? WS_VISIBLE : 0),
                        x, y, ww, wh, NULL, NULL, wc.hInstance, NULL);
    if (!wnd) return 0;
    { RAWINPUTDEVICE rid = { 1, 2, 0, wnd }; mouse_raw = RegisterRawInputDevices(&rid, 1, sizeof rid); if (!mouse_raw) LOG("gs: no raw mouse input (mouse look off)\n"); }
    { extern volatile DWORD g_wnd_thread; g_wnd_thread = GetCurrentThreadId(); }   /* gsthread.c: its waits serve sent messages */
    if (shown && g_cfg.fullscreen) set_fullscreen(wnd, g_cfg.fullscreen);
    if (g_vkdev) {   /* Vulkan draws: no OpenGL at all */
        if (shown && !gsvk_attach(wnd)) LOG("vk: cannot present to the window\n");
        LOG("gs: Vulkan, scale %dx, window on %s%s\n", S, mon_found ? mon_name : "the default monitor", mon_found == 2 ? " (3440x1440)" : "");
        gsgl_pump();
        return 1;
    }
    if (vkmode && !gsvk_attach(wnd)) { LOG("vk: cannot present to the window; OpenGL shows the picture\n"); vkmode = 0; }
    if (vkmode) glwnd = CreateWindowA("tenchurecomp", "tenchurecomp GL", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, NULL, NULL, wc.hInstance, NULL);
    if (vkmode && !glwnd) return 0;
    PIXELFORMATDESCRIPTOR pfd = { sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
    dc = GetDC(vkmode ? glwnd : wnd);
    int pf = ChoosePixelFormat(dc, &pfd);
    if (!pf || !SetPixelFormat(dc, pf, &pfd)) return 0;
    HGLRC legacy = wglCreateContext(dc);
    if (!legacy || !wglMakeCurrent(dc, legacy)) return 0;
    typedef HGLRC (WINAPI *create_fn)(HDC, HGLRC, const int *);
    create_fn create = (create_fn)(void *)wglGetProcAddress("wglCreateContextAttribsARB");
    if (!create) { LOG("gs: wglCreateContextAttribsARB missing\n"); return 0; }
    const int attrs[] = { 0x2091, 3, 0x2092, 3, 0x9126, 1, 0 };   /* 3.3 core */
    HGLRC core = create(dc, NULL, attrs);
    glrc = core;
    if (!core) { LOG("gs: no OpenGL 3.3 core context\n"); return 0; }
    wglMakeCurrent(dc, core); cgl_reset();
    wglDeleteContext(legacy);
    swap_interval_fn = (BOOL (WINAPI *)(int))(void *)wglGetProcAddress("wglSwapIntervalEXT");
    if (swap_interval_fn) swap_interval_fn(0);   /* choose_vsync() decides at the first present */
#define X(r, n, a) n = (r (APIENTRY *) a)(void *)wglGetProcAddress(#n); if (!n) { LOG("gs: missing %s\n", #n); return 0; }
    GLF(X)
#undef X
    LOG("gs: OpenGL %s (%s), scale %dx, window on %s%s\n", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER),
        S, mon_found ? mon_name : "the default monitor", mon_found == 2 ? " (3440x1440)" : "");

    prog = link(vs_src, fs_src);
    cprog = link(cvs_src, cfs_src);
    if (!prog || !cprog) return 0;
#define UL(f) U.f = glGetUniformLocation(prog, "u_" #f)
    UL(rtsize); UL(half); UL(yoff); UL(tex); UL(tme); UL(fst); UL(tfx); UL(tcc); UL(linear); UL(rt24); UL(aem);
    UL(tsize); UL(tmap); UL(wrap); UL(region); UL(ta0); UL(atst); UL(aref); UL(afail_pass); UL(fge); UL(fogcol);
    UL(abe); UL(csel); UL(pabe); UL(fba); UL(abd); UL(sgn); UL(fix); UL(snap);
    UL(mxl); UL(mmin); UL(lcm); UL(mipl); UL(mipk);
#undef UL
    for (int k = 1; k <= 6; k++) { char nm[16]; snprintf(nm, sizeof nm, "u_mip%d", k); U.mip[k] = glGetUniformLocation(prog, nm); }
    cu_dst = glGetUniformLocation(cprog, "u_dst"); cu_src = glGetUniformLocation(cprog, "u_src");
    cu_tex = glGetUniformLocation(cprog, "u_tex"); cu_alpha1 = glGetUniformLocation(cprog, "u_alpha1");
    cglUseProgram(prog); glUniform1i(U.tex, 0);
    for (int k = 1; k <= 6; k++) glUniform1i(U.mip[k], k);   /* mip levels 1..6 on texture units 1..6 */
    U.dstc = glGetUniformLocation(prog, "u_dstc"); U.dstread = glGetUniformLocation(prog, "u_dstread"); glUniform1i(U.dstc, 7);   /* destination copy (Ad) on unit 7 */
    cglUseProgram(cprog); glUniform1i(cu_tex, 0);
    if ((pprog = link(cvs_src, pfs_src))) {
        pu_dst = glGetUniformLocation(pprog, "u_dst"); pu_src = glGetUniformLocation(pprog, "u_src");
        pu_tex = glGetUniformLocation(pprog, "u_tex");
        cglUseProgram(pprog); glUniform1i(pu_tex, 0);
    } else LOG("gs: area-filter present shader failed; presenting with one bilinear tap\n");
    if ((sprog = link(cvs_src, sfs_src))) {
        su_dst = glGetUniformLocation(sprog, "u_dst"); su_src = glGetUniformLocation(sprog, "u_src");
        cglUseProgram(sprog); glUniform1i(glGetUniformLocation(sprog, "u_tex"), 0);
    } else LOG("gs: sharp-bilinear shader failed; presenting with one bilinear tap\n");
    if ((eprog = link(cvs_src, gl_fsr_easu_frag)) && (rprog = link(cvs_src, gl_fsr_rcas_frag))) {
        eu_dst = glGetUniformLocation(eprog, "u_dst"); eu_src = glGetUniformLocation(eprog, "u_src");
        cglUseProgram(eprog); glUniform1i(glGetUniformLocation(eprog, "u_tex"), 0);
        ru_dst = glGetUniformLocation(rprog, "u_dst"); ru_src = glGetUniformLocation(rprog, "u_src");
        cglUseProgram(rprog); glUniform1i(glGetUniformLocation(rprog, "u_tex"), 0);
    } else { if (eprog) glDeleteProgram(eprog); eprog = 0; LOG("gs: FSR 1 shaders failed; its filter draws as Smooth\n"); }
    if ((wprog = link(cvs_src, wfs_src))) {
        wu_dst = glGetUniformLocation(wprog, "u_dst"); wu_src = glGetUniformLocation(wprog, "u_src");
        wu_tex = glGetUniformLocation(wprog, "u_tex");
        wu_old = glGetUniformLocation(wprog, "u_old"); wu_wrap = glGetUniformLocation(wprog, "u_wrap"); wu_mask = glGetUniformLocation(wprog, "u_mask");
        cglUseProgram(wprog); glUniform1i(wu_tex, 0); glUniform1i(wu_old, 1);
    } else LOG("gs: colour wrap shader failed; COLCLAMP 0 clamps\n");

    glGenVertexArrays(1, &vao);
    cglBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    cglBindBuffer(GL_ARRAY_BUFFER, vbo);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(gs_vertex), (void *)offsetof(gs_vertex, x));
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(gs_vertex), (void *)offsetof(gs_vertex, r));
    glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(gs_vertex), (void *)offsetof(gs_vertex, s));
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, sizeof(gs_vertex), (void *)offsetof(gs_vertex, fog));
    for (int i = 0; i < 4; i++) glEnableVertexAttribArray(i);
    if (shown && !vkmode) { glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT); SwapBuffers(dc); }
    gl_warm_up();
    gsgl_pump();
    return 1;
}
