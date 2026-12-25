/* In-game menu: Esc (keyboard) or Select+Start (gamepad) pauses the game and
 * shows settings and Exit over the picture.
 *
 * The menu runs on the EE thread at a vblank (menu_vsync, from kernel.c): the
 * game does not run while it is open. Each pass presents the last frame again
 * with the overlay (gs_present_again); the GS stage (or the EE thread without
 * the graphics thread) draws it from menu_render(), a bitmap drawn with GDI.
 * Settings apply at once; the ones changed here are written to wrc.ini when
 * the menu closes (config_save). Keys come from the window (menu_on_key, in
 * the window procedure on this thread), pad buttons are polled. */
#include "rt.h"
#include "config.h"
#include <windows.h>
#include <stdlib.h>

/* other files */
void gsgl_pump(void);
int gsgl_has_focus(void);
int gsgl_window_shown(void);
int gsgl_is_fullscreen(void);
void gsgl_set_fullscreen(int on);
void gsgl_recheck_vsync(void);
void gsgl_request_scale(int s);
int gsgl_scale(void);
int gsgl_scale_match(void);
int gsgl_scale_max(void);
void gs_present_again(void);
int pad_menu_buttons(void); int pad_menu_buttons2(int b2[2]); int pad_owned_active(void);
void pad_rumble_stop(void);
int ws_active(void);
extern int g_pace_restart;
extern int g_spu_volume;
int g_turbo_cli;                   /* --turbo (scripted runs): no menu; frame_limit = 0 keeps it */

volatile int g_menu_open;          /* spu2.c: no underrun counting while paused */
volatile int g_menu_visible;       /* gs_gl.c: draw the overlay */
static volatile int open_request;

/* ---- items ---------------------------------------------------------------------- */
enum { IT_RESUME, IT_HDR_DISPLAY, IT_WIDE, IT_ASPECT, IT_FILTER, IT_FULL, IT_VSYNC, IT_SCALE, IT_MONITOR, IT_2D, IT_SKIP,
       IT_HDR_SOUND, IT_VOLUME, IT_HDR_CONTROLS, IT_PAD, IT_RUMBLE, IT_DEADZONE, IT_PAD1, IT_PAD2, IT_REMAP, IT_KEYS,
       IT_HDR_CHEATS, IT_GOD, IT_LOGS, IT_COPYLOG, IT_ABOUT, IT_EXIT, IT_N };
static const char *const label[IT_N] = {
    "Resume", "Display", "Widescreen", "Picture shape", "Filter", "Window mode", "Vsync", "3D resolution", "Monitor", "Menus and HUD", "Skip intro movie",
    "Sound", "Volume", "Controls", "Gamepad", "Vibration", "Stick dead zone", "Player 1 pad", "Player 2 pad", "Remap controller", "Remap keyboard and mouse",
    "Cheats", "God mode", "Open log folder", "Copy log", "About", "Exit game",
};

/* the remap pages, 1 the gamepad and 3 the keyboard and mouse: Back, Reset, on page 3 the two mouse settings, then one
   row per PS2 control, in two columns */
enum { RM_BACK, RM_RESET, KM_LOOK, KM_SPEED, RM_MAX = KM_SPEED + 1 + CFG_NKEYS };
static int rm_first(int pg) { return pg == 3 ? KM_SPEED + 1 : RM_RESET + 1; }
static int rm_n(int pg) { return rm_first(pg) + CFG_NKEYS; }
static int rm_rows(int pg) { return (rm_n(pg) + 1) / 2; }
int pad_capture(void);
static int page, sel2, capture, map_dirty, key_dirty;   /* capture: 1 wait for release, 2 wait for a press, 3 (keys) bound, wait for release */
static int test_vk, ntest;   /* MENU_TEST: k<code> holds that key; number of steps, 0 without a test */
static DWORD capture_t;
/* the About page (page 2): the version, the licences and the notices */
static const char *const about[] = {
    "Tenchu: Fatal Shadows, static recompilation",
    "",
    "This program: MIT licence, (c) 2026 ADHD-TISM.",
    "No game data is included. The game belongs to its owners.",
    "",
    "Third-party code:",
    "AMD FidelityFX Super Resolution 1.0, MIT, (c) 2021 AMD",
    "Vulkan headers, Apache-2.0 or MIT, (c) 2015-2026 The Khronos Group",
    "SDL 3 (SDL3.dll, gamepads), zlib licence, (c) Sam Lantinga",
    "",
    "Full licence texts: THIRD_PARTY_LICENSES.txt, with the game's files.",
};
/* version.txt in the game folder (the launcher writes it); "development build" without one */
const char *app_version(void) {
    static char v[32];
    if (v[0]) return v;
    FILE *f = fopen("version.txt", "r");
    if (f) { if (!fgets(v, sizeof v, f)) v[0] = 0; fclose(f); v[strcspn(v, "\r\n")] = 0; }
    if (!v[0]) snprintf(v, sizeof v, "development build");
    return v;
}
/* the game folder (the current directory: wrc.log and the older logs) in Explorer */
static void open_log_folder(void) {
    wchar_t dir[MAX_PATH], exe[MAX_PATH], cmd[2 * MAX_PATH + 8];
    DWORD n = GetCurrentDirectoryW(MAX_PATH, dir);
    UINT w = GetWindowsDirectoryW(exe, MAX_PATH - 16);
    if (!n || n >= MAX_PATH || !w || w >= MAX_PATH - 16) { LOG("menu: cannot find the log folder\n"); return; }
    wcscat(exe, L"\\explorer.exe");
    _snwprintf(cmd, 2 * MAX_PATH + 8, L"\"%ls\" \"%ls\"", exe, dir);
    STARTUPINFOW si = { sizeof si }; PROCESS_INFORMATION pi;
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { LOG("menu: cannot start Explorer (error %lu)\n", (unsigned long)GetLastError()); return; }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    LOG("menu: opened the log folder\n");
}
/* UTF-8 text onto the clipboard as Unicode text; 1 = done */
static int clipboard_set(const char *utf8) {
    int wn = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (wn <= 0) return 0;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (size_t)wn * sizeof(wchar_t));
    if (!g) return 0;
    wchar_t *w = GlobalLock(g);
    if (!w) { GlobalFree(g); return 0; }
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, wn);
    GlobalUnlock(g);
    /* clipboard history and other programs hold the clipboard for a moment after each change: try a few times */
    int open = 0;
    for (int k = 0; k < 5 && !(open = OpenClipboard(NULL)); k++) Sleep(10);
    if (!open) { GlobalFree(g); return 0; }
    int ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, g) != NULL;
    CloseClipboard();
    if (!ok) GlobalFree(g);   /* the clipboard owns it only once SetClipboardData took it */
    return ok;
}
/* Copy log: the end of this run's log (tenchu.log in the game folder, the current directory), 1 MB at most from a
   line start, onto the clipboard for a bug report. The user's profile folder is already written as %USERPROFILE%
   there (log.c). From the Mat Hoffman 2 runtime. 1 copied, -1 no log file, -2 could not copy, -3 empty */
static int copylog_state;
static int copy_log(void) {
    HANDLE h = CreateFileA("tenchu.log", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER sz; const LONGLONG cap = 1LL << 20;
    if (!GetFileSizeEx(h, &sz)) { CloseHandle(h); return -2; }
    int cut = sz.QuadPart > cap;
    LONGLONG from = cut ? sz.QuadPart - cap - 1 : 0;   /* one byte more: is the cut at a line start? */
    DWORD want = (DWORD)(sz.QuadPart - from), got = 0;
    char *buf = malloc((size_t)want + 1);
    LARGE_INTEGER at; at.QuadPart = from;
    int ok = buf && SetFilePointerEx(h, at, NULL, FILE_BEGIN) && ReadFile(h, buf, want, &got, NULL);
    CloseHandle(h);
    if (!ok || (cut && got == 0)) { free(buf); return -2; }   /* nothing put on the clipboard */
    for (DWORD k = 0; k < got; k++) if (!buf[k]) buf[k] = ' ';   /* a NUL would end the text early */
    buf[got] = 0;
    char *s = buf;
    if (cut) {   /* start at a whole line: right after the cut if it is a line start, else after the next newline */
        s = buf + 1;
        if (got && buf[0] != '\n') {
            char *nl = strchr(s, '\n');
            if (nl) s = nl + 1;
            else while (*s && ((unsigned char)*s & 0xc0) == 0x80) s++;   /* one long line: not mid-character */
        }
    }
    if (!*s) { free(buf); return -3; }                 /* nothing to copy: the clipboard is left as it is */
    ok = clipboard_set(s);
    LOG("menu: log %s (%u bytes)\n", ok ? "copied to the clipboard" : "could not be copied", (unsigned)strlen(s));
    free(buf);
    return ok ? 1 : -2;
}
static int is_header(int i) { return i == IT_HDR_DISPLAY || i == IT_HDR_SOUND || i == IT_HDR_CONTROLS || i == IT_HDR_CHEATS; }
static const char *const ini_key[IT_N] = {
    [IT_WIDE] = "widescreen", [IT_ASPECT] = "aspect", [IT_FILTER] = "filter", [IT_FULL] = "fullscreen",
    [IT_VSYNC] = "vsync", [IT_SCALE] = "scale", [IT_2D] = "layers_2d", [IT_VOLUME] = "volume", [IT_PAD] = "gamepad",
    [IT_RUMBLE] = "rumble", [IT_DEADZONE] = "deadzone", [IT_PAD1] = "pad1", [IT_PAD2] = "pad2", [IT_SKIP] = "skip_intro",
    [IT_MONITOR] = "monitor", [IT_GOD] = "god_mode",
};
/* Monitor row (gs_gl.c: the monitors found at start-up; config.c monitor_choose; from Mat Hoffman 2): Auto,
   Primary, then each monitor by its own name; the window moves there at the next start */
int gsgl_monitor_count(void); const char *gsgl_monitor_name(int i);
static char monitor_start[64]; static int monitor_start_set;   /* tenchu.ini monitor when the game started */
static const char *row_label(int i) {
    if (i == IT_MONITOR && monitor_start_set && strcmp(monitor_start, g_cfg.monitor)) return "Monitor (next start)";
    return label[i];
}
static int monitor_index(void) {   /* 0 Auto, 1 Primary, 2 + n a monitor by its full name; -1 other text */
    if (!g_cfg.monitor[0]) return 0;
    if (!_stricmp(g_cfg.monitor, "primary")) return 1;
    for (int k = 0; k < gsgl_monitor_count(); k++) if (!strcmp(g_cfg.monitor, gsgl_monitor_name(k))) return 2 + k;
    return -1;
}

static int sel = IT_RESUME, exit_armed, dirty[IT_N];

static void value_text(int i, char *out, size_t n) {
    out[0] = 0;
    switch (i) {
    case IT_WIDE: snprintf(out, n, "%s%s", ((const char *[]){ "Off (4:3)", "16:9", "21:9", "32:9" })[g_cfg.widescreen],
                           ""); break;
    case IT_ASPECT: snprintf(out, n, "%s", g_cfg.stretch ? "Stretch to window" : "Keep shape"); break;
    case IT_FILTER: snprintf(out, n, "%s", ((const char *[]){ "Smooth", "Sharp pixels", "Bilinear", "Sharp bilinear", "FSR 1" })[g_cfg.filter]); break;
    case IT_FULL: snprintf(out, n, "%s", ((const char *[]){ "Windowed", "Fullscreen", "Borderless" })[gsgl_is_fullscreen()]); break;
    case IT_MONITOR: { int m = monitor_index();
        const char *s = m == 0 ? "Auto" : m == 1 ? "Primary" : g_cfg.monitor;   /* -1: the text in tenchu.ini */
        size_t len = strlen(s);
        if (len <= 17) { snprintf(out, n, "%s", s); break; }               /* the value column holds about 17 */
        const char *hash = m >= 2 ? strrchr(s, '#') : NULL;                /* "Name#2": the #2 stays visible */
        size_t keep = hash && strlen(hash) <= 3 ? 14 - strlen(hash) : 14;
        while (keep > 0 && ((unsigned char)s[keep] & 0xc0) == 0x80) keep--;   /* not inside a UTF-8 character */
        snprintf(out, n, "%.*s...%s", (int)keep, s, hash && strlen(hash) <= 3 ? hash : ""); break; }
    case IT_VSYNC: snprintf(out, n, "%s", g_cfg.vsync ? "On" : "Off"); break;
    case IT_SCALE:
        if (gsgl_scale_match()) snprintf(out, n, "Match screen (%dx)", gsgl_scale());
        else snprintf(out, n, "%dx%s", gsgl_scale(), gsgl_scale() == 1 ? " (PS2)" : "");
        break;
    case IT_2D: snprintf(out, n, "%s", g_cfg.scaled_2d ? "At 3D resolution" : "Original"); break;
    case IT_VOLUME: snprintf(out, n, "%d%%", g_spu_volume); break;
    case IT_PAD: snprintf(out, n, "%s", g_cfg.gamepad ? "On" : "Off"); break;
    case IT_RUMBLE: snprintf(out, n, "%s", g_cfg.rumble ? "On" : "Off"); break;
    case IT_GOD: snprintf(out, n, "%s", g_cfg.god_mode ? "On" : "Off"); break;
    case IT_DEADZONE: if (g_cfg.deadzone < 0) snprintf(out, n, "Default"); else snprintf(out, n, "%d%%", g_cfg.deadzone); break;
    case IT_SKIP: snprintf(out, n, "%s", ((const char *[]){ "After first launch", "Always", "Never" })[g_cfg.skip_intro]); break;
    case IT_PAD1: snprintf(out, n, "%s", g_cfg.pad1 ? "Second gamepad" : "First gamepad"); break;
    case IT_PAD2: snprintf(out, n, "%s", g_cfg.pad2 == 0 ? "Off" : g_cfg.pad2 == 2 ? "Player 1's gamepad" : "Other gamepad"); break;
    case IT_COPYLOG: snprintf(out, n, "%s", copylog_state == 1 ? "Copied (Ctrl+V)" : copylog_state == -1 ? "No log file found" :
                              copylog_state == -2 ? "Could not copy" : copylog_state == -3 ? "The log is empty" : ""); break;
    case IT_EXIT: snprintf(out, n, "%s", exit_armed == 2 ? "Settings NOT saved: press again to exit" : exit_armed ? "Press again to exit" : ""); break;
    }
}

/* the ini value of a setting, as the launcher writes it */
static void ini_value(int i, char *out, size_t n) {
    switch (i) {
    case IT_ASPECT: snprintf(out, n, "%s", g_cfg.stretch ? "stretch" : "4:3"); break;
    case IT_FILTER: snprintf(out, n, "%s", ((const char *[]){ "smooth", "nearest", "bilinear", "sharp", "fsr" })[g_cfg.filter]); break;
    case IT_FULL: snprintf(out, n, "%d", gsgl_is_fullscreen()); break;
    case IT_MONITOR: snprintf(out, n, "%s", g_cfg.monitor[0] ? g_cfg.monitor : "auto"); break;
    case IT_SCALE: if (gsgl_scale_match()) snprintf(out, n, "auto"); else snprintf(out, n, "%d", gsgl_scale()); break;
    case IT_2D: snprintf(out, n, "%s", g_cfg.scaled_2d ? "scaled" : "native"); break;
    case IT_VOLUME: snprintf(out, n, "%d", g_spu_volume); break;
    case IT_PAD1: snprintf(out, n, "%s", g_cfg.pad1 ? "gamepad2" : "gamepad1"); break;
    case IT_PAD2: snprintf(out, n, "%s", g_cfg.pad2 == 0 ? "off" : g_cfg.pad2 == 2 ? "gamepad1" : "gamepad2"); break;
    case IT_SKIP: snprintf(out, n, "%s", config_skip_name(g_cfg.skip_intro)); break;
    case IT_DEADZONE: if (g_cfg.deadzone < 0) snprintf(out, n, "default"); else snprintf(out, n, "%d", g_cfg.deadzone); break;
    case IT_WIDE: snprintf(out, n, "%s", ((const char *[]){ "0", "1", "21:9", "32:9" })[g_cfg.widescreen]); break;
    default: snprintf(out, n, "%d", i == IT_VSYNC ? g_cfg.vsync :
                      i == IT_PAD ? g_cfg.gamepad : i == IT_GOD ? g_cfg.god_mode : g_cfg.rumble); break;
    }
}

/* left / right on item i (dir -1 / +1) */
static void change(int i, int dir) {
    switch (i) {
    case IT_WIDE: g_cfg.widescreen = (g_cfg.widescreen + (dir > 0 ? 1 : WS_COUNT - 1)) % WS_COUNT; break;
    case IT_ASPECT: g_cfg.stretch = !g_cfg.stretch; break;
    case IT_FILTER: g_cfg.filter = (g_cfg.filter + (dir > 0 ? 1 : FILTER_COUNT - 1)) % FILTER_COUNT; break;
    case IT_FULL: gsgl_set_fullscreen((gsgl_is_fullscreen() + (dir > 0 ? 1 : FULL_COUNT - 1)) % FULL_COUNT); break;
    case IT_VSYNC: g_cfg.vsync = !g_cfg.vsync; gsgl_recheck_vsync(); break;
    case IT_MONITOR: {   /* Auto, Primary, each monitor; text tenchu.ini had that names none of them starts at Auto */
        int count = 2 + gsgl_monitor_count(), m = monitor_index();
        m = m < 0 ? (dir > 0 ? 0 : count - 1) : (m + dir + count) % count;
        if (m == 0) g_cfg.monitor[0] = 0;
        else if (m == 1) snprintf(g_cfg.monitor, sizeof g_cfg.monitor, "primary");
        else snprintf(g_cfg.monitor, sizeof g_cfg.monitor, "%s", gsgl_monitor_name(m - 2));
        break;
    }
    case IT_SCALE: {   /* 1..the device's largest (8), then match screen */
        int max = gsgl_scale_max(), s = (gsgl_scale_match() ? max + 1 : gsgl_scale()) + dir;
        if (s < 1) s = max + 1;
        if (s > max + 1) s = 1;
        gsgl_request_scale(s > max ? SCALE_MATCH : s); break; }
    case IT_2D: g_cfg.scaled_2d = !g_cfg.scaled_2d; break;
    case IT_VOLUME: { int v = g_spu_volume + dir * 10; if (v < 0) v = 0; if (v > 100) v = 100;
                      if (v == g_spu_volume) return; g_spu_volume = v; break; }
    case IT_PAD: g_cfg.gamepad = !g_cfg.gamepad; break;
    case IT_RUMBLE: g_cfg.rumble = !g_cfg.rumble; break;
    case IT_GOD: g_cfg.god_mode = !g_cfg.god_mode; break;
    case IT_DEADZONE: {   /* Default, 5 to 40 in steps of 5 */
        int k = g_cfg.deadzone < 0 ? 0 : (g_cfg.deadzone + 4) / 5;
        if (k > 8) k = 8;
        k = (k + (dir > 0 ? 1 : 8)) % 9;
        g_cfg.deadzone = k ? k * 5 : -1; break; }
    case IT_SKIP: g_cfg.skip_intro = (g_cfg.skip_intro + (dir > 0 ? 1 : SKIP_COUNT - 1)) % SKIP_COUNT; break;
    case IT_PAD1: g_cfg.pad1 = !g_cfg.pad1; break;
    case IT_PAD2: g_cfg.pad2 = (g_cfg.pad2 + (dir > 0 ? 1 : 2)) % 3; break;
    default: return;
    }
    dirty[i] = 1;
}

/* ---- the picture: GDI into a 32-bit bitmap ------------------------------------------- */
static SRWLOCK lock = SRWLOCK_INIT;
static volatile LONG version = 1;
static void touched(void) { InterlockedIncrement(&version); }
int menu_version(void) { return (int)version; }

#define MW 720
#define ROW 44
static int menu_h(void) { return 96 + IT_N * ROW + 64; }
void menu_size(int *w, int *h) { *w = MW; *h = menu_h(); }

/* the binding text of remap row i */
static void remap_text(int i, char *out, size_t n) {
    out[0] = 0;
    if (page == 3 && i == KM_LOOK) snprintf(out, n, "%s", g_cfg.mouse_look ? "On" : "Off");
    if (page == 3 && i == KM_SPEED) snprintf(out, n, "%d", g_cfg.mouse_sens);
    if (i < rm_first(page) || i >= rm_n(page)) return;
    int b = i - rm_first(page), a = g_cfg.padmap[b][0], c = g_cfg.padmap[b][1];
    if (capture && capture < 3 && sel2 == i) snprintf(out, n, "press...");
    else if (page == 3) cfg_key_value(b, 1, out, (int)n);
    else if (c) snprintf(out, n, "%s + %s", cfg_source_label(a), cfg_source_label(c));
    else snprintf(out, n, "%s", cfg_source_label(a));
}

/* rows / values copied under the lock: the renderer may run on the GS stage */
typedef struct { int sel, page, sel2, capture; char val[IT_N][48]; char lab[IT_N][32]; char rm[RM_MAX][48]; } snap_t;
static snap_t snap;
static void snapshot(void) {
    static snap_t s;
    memset(&s, 0, sizeof s);                 /* zeroed past each string: compared whole below */
    s.sel = sel; s.page = page; s.sel2 = sel2; s.capture = capture;
    for (int i = 0; i < IT_N; i++) { value_text(i, s.val[i], sizeof s.val[i]); snprintf(s.lab[i], sizeof s.lab[i], "%s", row_label(i)); }
    for (int i = 0; i < RM_MAX; i++) remap_text(i, s.rm[i], sizeof s.rm[i]);
    AcquireSRWLockExclusive(&lock);
    int same = !memcmp(&snap, &s, sizeof s);
    snap = s;
    ReleaseSRWLockExclusive(&lock);
    if (!same) touched();   /* the presenting thread draws and uploads it again */
}

/* debug: MENU_DUMP=<file.ppm> saves the menu each time it is drawn */
static void menu_dump(const u32 *pix, int w, int h) {
    static int init; static const char *d; if (!init) { init = 1; d = getenv("MENU_DUMP"); }
    FILE *f = d ? fopen(d, "wb") : 0;
    if (f) { fprintf(f, "P6\n%d %d\n255\n", w, h); for (int k = 0; k < w * h; k++) { u8 rgb[3] = { (u8)pix[k], (u8)(pix[k] >> 8), (u8)(pix[k] >> 16) }; fwrite(rgb, 1, 3, f); } fclose(f); }
}

/* pix: MW x menu_h() pixels, top row first, RGBA in memory order (alpha set) */
void menu_render(u32 *pix) {
    static HDC mdc; static HBITMAP bmp; static u32 *bits; static HFONT f_big, f_norm, f_bold, f_small;
    int w = MW, h = menu_h();
    if (!mdc) {
        mdc = CreateCompatibleDC(NULL);
        BITMAPINFO bi = { 0 };
        bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        bmp = mdc ? CreateDIBSection(mdc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0) : NULL;
        if (!bmp || !bits) {   /* no bitmap (out of memory): blank this time, try again next time (Codex) */
            if (bmp) DeleteObject(bmp);
            if (mdc) DeleteDC(mdc);
            mdc = NULL; bmp = NULL; bits = NULL;
            memset(pix, 0, (size_t)w * h * 4); touched(); return;   /* a new version: the renderer asks again (Codex) */
        }
        SelectObject(mdc, bmp);
        f_big = CreateFontA(-40, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
        f_norm = CreateFontA(-26, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
        f_bold = CreateFontA(-22, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
        f_small = CreateFontA(-20, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
    }
    if (!bits) { memset(pix, 0, (size_t)w * h * 4); return; }
    static snap_t sn;
    AcquireSRWLockShared(&lock);
    sn = snap;
    ReleaseSRWLockShared(&lock);
    int s = sn.sel; char (*val)[48] = sn.val;

    RECT all = { 0, 0, w, h };
    HBRUSH bg = CreateSolidBrush(RGB(18, 20, 26)), hi = CreateSolidBrush(RGB(40, 92, 170));
    FillRect(mdc, &all, bg);
    SetBkMode(mdc, TRANSPARENT);
    SelectObject(mdc, f_big); SetTextColor(mdc, RGB(255, 255, 255));
    RECT t = { 32, 24, w - 32, 80 };
    DrawTextA(mdc, sn.page == 1 ? "Remap controller" : sn.page == 3 ? "Remap keyboard and mouse" : sn.page == 2 ? "About" : "Paused", -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    if (sn.page == 2) {
        SelectObject(mdc, f_small); SetTextColor(mdc, RGB(235, 235, 235));
        char ver[64]; snprintf(ver, sizeof ver, "Version: %s", app_version());
        for (int i = -1; i < (int)(sizeof about / sizeof about[0]); i++) {
            int y = 96 + (i + 1) * 36;
            RECT r = { 32, y, w - 32, y + 32 };
            DrawTextA(mdc, i < 0 ? ver : about[i], -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }
        SetTextColor(mdc, RGB(150, 155, 165));
        RECT fr = { 32, h - 56, w - 32, h - 16 };
        DrawTextA(mdc, "Enter/Cross or Esc/Circle: back", -1, &fr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        DeleteObject(bg); DeleteObject(hi);
        GdiFlush();
        for (int k = 0; k < w * h; k++) {
            u32 c = bits[k];
            pix[k] = ((c >> 16) & 0xff) | (c & 0xff00) | ((c & 0xff) << 16) | (232u << 24);
        }
        menu_dump(pix, w, h);
        return;
    }
    if (sn.page) {   /* two columns: the action on the left of each, its button on the right */
        int cw = (w - 40) / 2, first = rm_first(sn.page), rows = rm_rows(sn.page), n = rm_n(sn.page);
        for (int i = 0; i < n; i++) {
            int x0 = 20 + (i / rows) * cw, y = 96 + (i % rows) * ROW;
            RECT r = { x0, y, x0 + cw - 8, y + ROW - 4 };
            if (i == sn.sel2) FillRect(mdc, &r, hi);
            SelectObject(mdc, f_small);
            SetTextColor(mdc, i < first ? RGB(120, 170, 235) : RGB(235, 235, 235));
            RECT lr = { x0 + 12, y, x0 + cw - 20, y + ROW - 4 };
            DrawTextA(mdc, i == RM_BACK ? "Back" : i == RM_RESET ? "Reset to defaults" :
                      i >= first ? cfg_action_label(i - first) : i == KM_LOOK ? "Mouse look" : "Mouse speed",
                      -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            SetTextColor(mdc, sn.capture && i == sn.sel2 ? RGB(255, 220, 120) : RGB(255, 255, 255));
            DrawTextA(mdc, sn.rm[i], -1, &lr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        }
        SelectObject(mdc, f_small); SetTextColor(mdc, RGB(150, 155, 165));
        RECT fr = { 32, h - 56, w - 32, h - 16 };
        DrawTextA(mdc, sn.capture ? sn.page == 3 ? "Press the key or mouse button to use    Esc: cancel"
                                                : "Press the pad button, trigger or stick direction to use    Esc: cancel"
                                  : sn.page == 3 && (sn.sel2 == KM_LOOK || sn.sel2 == KM_SPEED) ? "Left/Right: change    Esc/Circle: back"
                                  : "Enter/Cross: rebind    Triangle/Delete: clear    Esc/Circle: back", -1, &fr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        DeleteObject(bg); DeleteObject(hi);
        GdiFlush();
        for (int k = 0; k < w * h; k++) {
            u32 c = bits[k];
            pix[k] = ((c >> 16) & 0xff) | (c & 0xff00) | ((c & 0xff) << 16) | (232u << 24);
        }
        menu_dump(pix, w, h);
        return;
    }
    for (int i = 0; i < IT_N; i++) {
        int y = 96 + i * ROW;
        RECT r = { 20, y, w - 20, y + ROW - 4 };
        if (is_header(i)) {
            SelectObject(mdc, f_bold); SetTextColor(mdc, RGB(120, 170, 235));
            RECT hr = { 32, y + 10, w - 32, y + ROW };
            DrawTextA(mdc, label[i], -1, &hr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            continue;
        }
        if (i == s) FillRect(mdc, &r, hi);
        SelectObject(mdc, f_norm);
        SetTextColor(mdc, i == IT_EXIT ? RGB(255, 140, 130) : RGB(235, 235, 235));
        RECT lr = { 48, y, w / 2 + 40, y + ROW - 4 };
        DrawTextA(mdc, sn.lab[i], -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SetTextColor(mdc, RGB(255, 255, 255));
        RECT vr = { w / 2 - 20, y, w - 48, y + ROW - 4 };
        if (val[i][0]) {
            char v[64];
            if (i != s || i == IT_EXIT || i == IT_COPYLOG) snprintf(v, sizeof v, "%s", val[i]);   /* actions: no <  > */ else snprintf(v, sizeof v, "<  %s  >", val[i]);
            DrawTextA(mdc, v, -1, &vr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);   /* a name with & */
        }
    }
    SelectObject(mdc, f_small); SetTextColor(mdc, RGB(150, 155, 165));
    RECT fr = { 32, h - 56, w - 32, h - 16 };
    DrawTextA(mdc, "Up/Down: pick  Left/Right: change  Enter/Cross: select  Esc/Circle: resume", -1, &fr,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    DeleteObject(bg); DeleteObject(hi);
    GdiFlush();
    /* BGRX -> RGBA with the panel slightly see-through */
    for (int k = 0; k < w * h; k++) {
        u32 c = bits[k];
        pix[k] = ((c >> 16) & 0xff) | (c & 0xff00) | ((c & 0xff) << 16) | (232u << 24);
    }
    menu_dump(pix, w, h);
}

/* ---- input --------------------------------------------------------------------------- */
enum { A_NONE, A_UP, A_DOWN, A_LEFT, A_RIGHT, A_OK, A_BACK, A_CLEAR };
static int keyq[16], nkeys;
static int arrow_fresh[4];   /* this menu saw a fresh press of that arrow: only then does holding it repeat (a key held
                                in play when the menu opened by itself, a pad unplugged, must not scroll the rows) */
static int unplug_open;      /* pad.c asked for this opening: actions wait 300 ms */

/* from the window procedure: 1 = the menu took the key */
int menu_on_key(WPARAM vk, LPARAM l) {
    int repeat = (l >> 30) & 1;           /* auto-repeat of a held key */
    if (!g_menu_open) {
        if (vk == VK_ESCAPE) { if (!repeat) open_request = 1; return 1; }
        return 0;
    }
    if (repeat && (vk == VK_ESCAPE || vk == VK_RETURN || vk == VK_SPACE || vk == VK_BACK)) return 1;   /* arrows repeat */
    if (vk >= VK_LEFT && vk <= VK_DOWN) {   /* VK_LEFT, VK_UP, VK_RIGHT, VK_DOWN are 0x25..0x28 */
        if (!repeat) arrow_fresh[vk - VK_LEFT] = 1;
        else if (!arrow_fresh[vk - VK_LEFT]) return 1;
    }
    int a = vk == VK_UP ? A_UP : vk == VK_DOWN ? A_DOWN : vk == VK_LEFT ? A_LEFT : vk == VK_RIGHT ? A_RIGHT :
            vk == VK_RETURN || vk == VK_SPACE ? A_OK : vk == VK_ESCAPE || vk == VK_BACK ? A_BACK : vk == VK_DELETE ? A_CLEAR : A_NONE;
    if (a != A_NONE && nkeys < 16) keyq[nkeys++] = a;
    return 1;
}

/* pad: newly pressed buttons, held d-pad repeats */
#define XB_UP 0x0001
#define XB_DOWN 0x0002
#define XB_LEFT 0x0004
#define XB_RIGHT 0x0008
#define XB_START 0x0010
#define XB_BACK 0x0020
#define XB_A 0x1000
#define XB_B 0x2000
#define XB_Y 0x8000
static int pad_prev;
static DWORD repeat_at;
static int rep_armed;   /* a direction was pressed (an edge) while focused: only then does holding repeat (Codex) */
#define CHORD(x) (((x) & (XB_BACK | XB_START)) == (XB_BACK | XB_START))
static int pad_actions(int *out, int max) {
    /* in the background the pads belong to another program: nothing counts, and
       everything held then must be released before it counts again (Codex) */
    if (!gsgl_has_focus()) { pad_prev = 0xffff; rep_armed = 0; repeat_at = GetTickCount() + 350; return 0; }
    int b2[2], b = pad_menu_buttons2(b2), n = 0, now = b & ~pad_prev;
    DWORD t = GetTickCount();
    int dirs = b & (XB_UP | XB_DOWN | XB_LEFT | XB_RIGHT);
    if (now & dirs) { repeat_at = t + 350; rep_armed = 1; }
    else if (!dirs) rep_armed = 0;
    else if (rep_armed && (int)(t - repeat_at) >= 0) { now |= dirs; repeat_at = t + 110; }
    pad_prev = b;
    if (now & XB_UP && n < max) out[n++] = A_UP;
    if (now & XB_DOWN && n < max) out[n++] = A_DOWN;
    if (now & XB_LEFT && n < max) out[n++] = A_LEFT;
    if (now & XB_RIGHT && n < max) out[n++] = A_RIGHT;
    if (now & XB_A && !(now & dirs) && n < max)   /* not on a row another pad moved to in the same poll (Codex) */
        out[n++] = A_OK;
    if (now & XB_Y && page && n < max) out[n++] = A_CLEAR;
    if ((now & XB_B || ((CHORD(b2[0]) || CHORD(b2[1])) && now & (XB_BACK | XB_START))) && n < max) out[n++] = A_BACK;
    return n;
}

static int held_any(void) {
    int b = pad_menu_buttons() & (XB_UP | XB_DOWN | XB_LEFT | XB_RIGHT | XB_START | XB_BACK | XB_A | XB_B);
    if (b || pad_owned_active()) return 1;   /* any pad input the game would see, triggers and sticks too */
    if (!gsgl_has_focus()) return 0;
    static const int vk[] = { VK_ESCAPE, VK_RETURN, VK_SPACE, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_BACK };
    for (unsigned k = 0; k < sizeof vk / sizeof vk[0]; k++) if (GetAsyncKeyState(vk[k]) & 0x8000) return 1;
    return 0;
}

static void move(int d) {
    exit_armed = 0;
    do { sel = (sel + d + IT_N) % IT_N; } while (is_header(sel));
}

/* write the settings changed since the menu opened into wrc.ini (on close,
   on Exit game and when the window is closed with the menu open) */
int menu_save_pending(void) {
    enum { MAXK = IT_N + 2 * CFG_NKEYS + 2 };
    const char *keys[MAXK], *vals[MAXK]; char buf[MAXK][72]; int nk = 0;   /* a monitor name: 63 + "#n" */
    for (int i = 0; i < IT_N; i++) {
        if (!dirty[i] || !ini_key[i]) continue;
        ini_value(i, buf[nk], sizeof buf[nk]);
        keys[nk] = ini_key[i]; vals[nk] = buf[nk]; nk++;
    }
    if (map_dirty) {   /* every binding: the file then holds the whole layout */
        for (int b = 0; b < CFG_NKEYS; b++) { cfg_pad_value(b, buf[nk], sizeof buf[nk]); keys[nk] = cfg_pad_key(b); vals[nk] = buf[nk]; nk++; }
    }
    if (key_dirty) {
        for (int b = 0; b < CFG_NKEYS; b++) { cfg_key_value(b, 0, buf[nk], sizeof buf[nk]); keys[nk] = cfg_key_setting(b); vals[nk] = buf[nk]; nk++; }
        snprintf(buf[nk], sizeof buf[nk], "%d", g_cfg.mouse_look); keys[nk] = "mouse_look"; vals[nk] = buf[nk]; nk++;
        snprintf(buf[nk], sizeof buf[nk], "%d", g_cfg.mouse_sens); keys[nk] = "mouse_sens"; vals[nk] = buf[nk]; nk++;
    }
    if (!nk) return 0;
    int ok = config_save(keys, vals, nk);
    if (ok) {   /* clear the marks only once written: a failed save is tried again at the next close (Codex) */
        for (int i = 0; i < IT_N; i++) if (ini_key[i]) dirty[i] = 0;
        map_dirty = key_dirty = 0;
    }
    return ok ? 1 : -1;   /* 1 saved, 0 nothing to save, -1 the save failed */
}

/* one action on a remap page; returns 1 to leave the page */
static int remap_action(int a) {
    int first = rm_first(page), n = rm_n(page), rows = rm_rows(page), *changed = page == 3 ? &key_dirty : &map_dirty;
    if (page == 3 && (sel2 == KM_LOOK || sel2 == KM_SPEED) && (a == A_LEFT || a == A_RIGHT || a == A_OK)) {
        int v = g_cfg.mouse_sens + (a == A_LEFT ? -1 : 1);
        if (sel2 == KM_LOOK) g_cfg.mouse_look = !g_cfg.mouse_look;
        else if (v >= 1 && v <= 50) g_cfg.mouse_sens = v;
        key_dirty = 1;
        return 0;
    }
    switch (a) {
    case A_UP: sel2 = (sel2 + n - 1) % n; break;
    case A_DOWN: sel2 = (sel2 + 1) % n; break;
    case A_LEFT: case A_RIGHT: { int c = sel2 / rows, r = sel2 % rows, nc = 1 - c;
        int t = nc * rows + r; sel2 = t < n ? t : n - 1; break; }
    case A_BACK: return 1;
    case A_CLEAR:
        if (sel2 >= first) { int *m = page == 3 ? g_cfg.keys[sel2 - first] : g_cfg.padmap[sel2 - first]; m[0] = m[1] = 0; *changed = 1; }   /* 0 = none in both */
        break;
    case A_OK:
        if (sel2 == RM_BACK) return 1;
        if (sel2 == RM_RESET) { if (page == 3) cfg_key_defaults(); else cfg_pad_defaults(); *changed = 1; break; }
        capture = 1; capture_t = GetTickCount();
        LOG("menu: binding %s\n", cfg_control_label(sel2 - first));
        break;
    }
    return 0;
}

/* page 3: the same for a key or mouse button. The key's own message is dropped while capture is set, so it stays set
   until the key is released: Enter just bound must not select a row, nor a held arrow move */
static void capture_key(void) {
    if (capture < 3 && GetTickCount() - capture_t > 8000) { capture = 0; LOG("menu: binding timed out\n"); return; }
    if (!ntest && !gsgl_has_focus()) { if (capture == 3) capture = 0; else capture = 1; return; }
    if (!ntest && capture < 3 && GetAsyncKeyState(VK_ESCAPE) & 0x8000) { capture = 0; LOG("menu: binding cancelled\n"); return; }
    int vk = ntest ? test_vk : cfg_key_held(), b = sel2 - rm_first(3);
    if (capture != 2) {
        if (vk) return;
        if (capture == 1) { capture = 2; return; }
        capture = 0; memset(arrow_fresh, 0, sizeof arrow_fresh);
        if (sel2 + 1 < rm_n(3)) sel2++;
        return;
    }
    if (!vk) return;
    g_cfg.keys[b][0] = vk; g_cfg.keys[b][1] = 0; key_dirty = 1; capture = 3;
    char t[64]; cfg_key_value(b, 0, t, sizeof t);
    LOG("menu: %s -> key %s\n", cfg_control_label(b), t);
}

/* capture: wait until nothing is held, then take the first input pressed (8 s at most) */
static void capture_step(void) {
    if (GetTickCount() - capture_t > 8000) { capture = 0; LOG("menu: binding timed out\n"); return; }
    if (!gsgl_has_focus()) { capture = 1; return; }   /* in the background: take nothing, and wait for neutral again */
    int s = pad_capture();
    if (capture == 1) { if (!s) capture = 2; return; }
    if (!s) return;
    int b = sel2 - rm_first(1);
    g_cfg.padmap[b][0] = s; g_cfg.padmap[b][1] = PS_NONE; map_dirty = 1;
    LOG("menu: %s -> %s\n", cfg_control_label(b), cfg_source_name(s));
    capture = 0;
    if (sel2 + 1 < rm_n(1)) sel2++;              /* on to the next control */
    pad_prev = 0xffff; rep_armed = 0;         /* the press is not a menu action: wait for its release */
}

static int test_next(void);

/* ---- the pause loop ---------------------------------------------------------------- */
static void run_menu(void) {
    g_menu_open = 1;
    pad_rumble_stop();
    sel = IT_RESUME; exit_armed = 0; copylog_state = 0; nkeys = 0; page = 0; capture = 0;
    memset(arrow_fresh, 0, sizeof arrow_fresh); rep_armed = 0;
    if (!monitor_start_set) {      /* the monitor setting the window was placed by (only the menu changes it) */
        snprintf(monitor_start, sizeof monitor_start, "%s", g_cfg.monitor); monitor_start_set = 1;
    }
    DWORD quiet_until = unplug_open ? GetTickCount() + 300 : 0; unplug_open = 0;
    /* dirty marks are kept: a save that failed at the last close is tried again (Codex) */
    snapshot();                             /* the panel is ready before it shows */
    g_menu_visible = 1;
    pad_prev = pad_menu_buttons();          /* the buttons that opened it are not presses */
    LOG("menu: opened at frame %llu\n", (unsigned long long)g_frame);
    int done = 0;
    while (!done) {
        gsgl_pump();
        int act[24], n = 0;
        for (int k = 0; k < nkeys && n < 24; k++) act[n++] = keyq[k];
        nkeys = 0;
        int quiet = quiet_until && (int)(GetTickCount() - quiet_until) < 0;   /* opened by an unplugged pad: input in flight is not for the menu */
        if (!quiet) quiet_until = 0;
        if (quiet) n = 0;
        if (!quiet && ntest > 0) { int t = test_next(); if (t != A_NONE && n < 24) act[n++] = t; }   /* MENU_TEST */
        if (capture) {   /* binding: only Esc (keyboard) cancels; pad input goes to the binding */
            if (page == 3) capture_key();   /* it reads Esc itself: Backspace is a key to bind */
            else for (int k = 0; k < n; k++) if (act[k] == A_BACK) { capture = 0; LOG("menu: binding cancelled\n"); }
            if (capture && page == 1) capture_step();
            pad_prev = pad_prev == 0xffff ? 0xffff : pad_menu_buttons();
            n = 0;
        } else n += pad_actions(act + n, 24 - n);
        if (quiet) n = 0;
        if (page == 2) {
            for (int k = 0; k < n; k++) if (act[k] == A_OK || act[k] == A_BACK) { page = 0; break; }
            n = 0;
        }
        if (page) {
            for (int k = 0; k < n && !capture && page != 2; k++) if (remap_action(act[k])) { page = 0; break; }
            n = 0;
        }
        for (int k = 0; k < n && !done; k++) {
            switch (act[k]) {
            case A_UP: move(-1); break;
            case A_DOWN: move(1); break;
            case A_LEFT: case A_RIGHT: change(sel, act[k] == A_LEFT ? -1 : 1); break;
            case A_BACK: done = 1; break;
            case A_OK:
                if (sel == IT_RESUME) done = 1;
                else if (sel == IT_REMAP) { page = 1; sel2 = rm_first(1); }
                else if (sel == IT_KEYS) { page = 3; sel2 = rm_first(3); }
                else if (sel == IT_ABOUT) { page = 2; n = 0; }
                else if (sel == IT_LOGS) open_log_folder();
                else if (sel == IT_COPYLOG) copylog_state = copy_log();
                else if (sel == IT_EXIT) {
                    /* a failed save is shown first; a second press after that exits anyway (Codex) */
                    if (exit_armed) {
                        if (exit_armed == 1 && menu_save_pending() < 0) {   /* show it before any further press counts (Codex) */
                            exit_armed = 2; LOG("menu: settings not saved, exit asked again\n"); n = 0; break;
                        }
                        LOG("menu: exit\n"); pad_rumble_stop(); exit(0);
                    }
                    exit_armed = 1;
                } else change(sel, 1);
                break;
            }
        }
        snapshot();
        gs_present_again();
        Sleep(16);
    }
    g_menu_visible = 0;
    int saved = menu_save_pending() > 0;
    /* keys or buttons still held would reach the game: wait for them to go (1.5 s at most) */
    DWORD t0 = GetTickCount();
    while (held_any() && GetTickCount() - t0 < 1500) { gsgl_pump(); gs_present_again(); Sleep(16); }
    nkeys = 0;
    g_pace_restart = 1;                     /* the pause is not a slow frame */
    { void pad_menu_closed(void); pad_menu_closed(); }   /* a pad plugged back in during the pause works at once */
    g_menu_open = 0;
    LOG("menu: closed%s\n", saved ? ", settings saved" : "");
}

/* MENU_TEST=<frame>:<key>,<key>,... (debug): open the menu at that frame and
   feed it one key every 4 passes: up down left right ok back clear; k<code> holds that virtual key for 4 passes (binding) */
static int test_keys[64], test_loaded, test_pos; static u64 test_at;
static void test_load(void) {
    test_loaded = 1;
    const char *e = getenv("MENU_TEST");
    if (!e) return;
    test_at = strtoull(e, 0, 10);
    const char *p = strchr(e, ':');
    while (p && *p && ntest < 64) {
        p++;
        int a = !strncmp(p, "up", 2) ? A_UP : !strncmp(p, "down", 4) ? A_DOWN : !strncmp(p, "left", 4) ? A_LEFT :
                !strncmp(p, "right", 5) ? A_RIGHT : !strncmp(p, "ok", 2) ? A_OK : !strncmp(p, "back", 4) ? A_BACK : !strncmp(p, "clear", 5) ? A_CLEAR : *p == 'k' ? 1000 + atoi(p + 1) : A_NONE;
        if (a != A_NONE) test_keys[ntest++] = a;
        p = strchr(p, ',');
    }
    LOG("menu: test at frame %llu with %d keys\n", (unsigned long long)test_at, ntest);
}
/* run_menu asks for the next scripted key (A_NONE: none this pass) */
static int test_next(void) {
    static int pass;
    if (++pass % 4) return A_NONE;
    test_vk = 0;
    if (test_pos >= ntest) return A_NONE;
    int a = test_keys[test_pos++];
    if (a >= 1000) { test_vk = a - 1000; return A_NONE; }
    return a;
}

/* pad.c: a player's gamepad was disconnected: open the menu at the next vblank (EE thread, as pad.c) */
void menu_request_open(void) { open_request = 1; unplug_open = 1; }

/* every vblank, on the EE thread (kernel.c) */
void menu_vsync(void) {
    if (!test_loaded) test_load();
    if (ntest > 0 && g_frame == test_at) open_request = 1;
    if (g_turbo_cli || !gsgl_window_shown()) return;
    int b2[2]; pad_menu_buttons2(b2);
    static int combo_prev;
    /* one pad's Start+Back, and only while the window has focus (Codex) */
    int combo = gsgl_has_focus() && (CHORD(b2[0]) || CHORD(b2[1]));
    if (combo && !combo_prev) open_request = 1;
    combo_prev = combo;
    if (!open_request) return;
    open_request = 0;
    run_menu();
    pad_menu_buttons2(b2); combo_prev = CHORD(b2[0]) || CHORD(b2[1]);
}
