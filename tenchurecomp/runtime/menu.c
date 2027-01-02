/* In-game menu: Esc (keyboard) or Select+Start (gamepad) pauses the game and
 * shows settings and Exit over the picture.
 *
 * The menu runs on the EE thread at a vblank (menu_vsync, from kernel.c): the
 * game does not run while it is open. Each pass presents the last frame again
 * with the overlay (gs_present_again); the GS stage (or the EE thread without
 * the graphics thread) draws it from menu_render(), a picture of the window's size.
 * Settings apply at once; the ones changed here are written to wrc.ini when
 * the menu closes (config_save). Keys come from the window (menu_on_key, in
 * the window procedure on this thread), pad buttons are polled. */
#include "rt.h"
#include "config.h"
#include <windows.h>
#include <math.h>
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
/* in tab order: a tab is the rows from its first one to the next tab's */
enum { IT_RESUME, IT_SKIP, IT_GOD, IT_RESET, IT_EXIT,
       IT_WIDE, IT_FULL, IT_SCALE, IT_FILTER, IT_VSYNC, IT_ASPECT, IT_2D, IT_HD, IT_BLUR, IT_MONITOR,
       IT_VOLUME,
       IT_PAD, IT_RUMBLE, IT_DEADZONE, IT_PAD1, IT_PAD2, IT_REMAP, IT_KEYS,
       IT_LOGS, IT_COPYLOG, IT_ABOUT, IT_N };
enum { TAB_GAME, TAB_DISPLAY, TAB_SOUND, TAB_CONTROLS, TAB_HELP, TAB_N };
static const int tab_first[TAB_N + 1] = { IT_RESUME, IT_WIDE, IT_VOLUME, IT_PAD, IT_LOGS, IT_N };
static const char *const tab_name[TAB_N] = { "Game", "Display", "Sound", "Controls", "Help" };
static int tab_of(int i) { int t = 0; while (i >= tab_first[t + 1]) t++; return t; }
static const char *const label[IT_N] = {
    "Resume", "Skip intro movie", "God mode", "Reset settings", "Exit game",
    "Widescreen", "Window mode", "3D resolution", "Filter", "Vsync", "Picture shape", "Menus and HUD", "HD textures", "Motion blur", "Monitor",
    "Volume",
    "Gamepad", "Vibration", "Stick dead zone", "Player 1 pad", "Player 2 pad", "Remap controller", "Remap keyboard and mouse",
    "Open log folder", "Copy log", "About",
};
static const char *const help[IT_N] = {
    [IT_RESUME] = "Go back to the game.",
    [IT_SKIP] = "The opening movie at the start of the game. The company logos always show.",
    [IT_GOD] = "A cheat: player 1 loses no health.",
    [IT_RESET] = "Returns the settings of all sections to their defaults. Your button and key layouts stay as they are.",
    [IT_EXIT] = "Closes the game. Progress since your last save is lost.",
    [IT_WIDE] = "Shows more of the 3D scene at the sides. Menus and story pages stay 4:3.",
    [IT_FULL] = "Borderless looks like Fullscreen. Try it if switching to another program stops the game for a moment.",
    [IT_SCALE] = "Higher is sharper and needs a faster graphics card. If the game slows down, lower this.",
    [IT_FILTER] = "How the picture is scaled to the window.",
    [IT_VSYNC] = "Shows frames in step with a 60 or 120 Hz screen, which stops tearing.",
    [IT_ASPECT] = "Keep shape leaves black bars where the picture does not fit. Stretch fills the window.",
    [IT_2D] = "At 3D resolution makes menus, text and movies clearer. Original keeps the PS2's pixels.",
    [IT_BLUR] = "The original's blur in stealth kills. Off keeps the picture sharp.",
    [IT_HD] = "Draws the larger pictures in the game folder's textures\\pack in place of the PS2's textures.",
    [IT_MONITOR] = "The monitor the game opens on. A change counts from the next start.",
    [IT_VOLUME] = "The volume of the whole game.",
    [IT_PAD] = "Off ignores all gamepads. The keyboard always works.",
    [IT_RUMBLE] = "The gamepad vibrates when the game asks for it.",
    [IT_DEADZONE] = "How far a stick must move before it counts. If the character or the camera moves by itself, raise this.",
    [IT_PAD1] = "The gamepad that controls player 1.",
    [IT_PAD2] = "The gamepad that controls player 2. With player 1's gamepad, player 1 uses the keyboard.",
    [IT_REMAP] = "Choose the gamepad button for each action.",
    [IT_KEYS] = "Choose the key or mouse button for each action, and the mouse speed.",
    [IT_LOGS] = "Opens the game's folder. tenchu.log is the log of this run.",
    [IT_COPYLOG] = "Puts the log on the clipboard, ready to paste into a bug report.",
    [IT_ABOUT] = "The version and the licences.",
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
static const char *const ini_key[IT_N] = {
    [IT_WIDE] = "widescreen", [IT_ASPECT] = "aspect", [IT_FILTER] = "filter", [IT_FULL] = "fullscreen",
    [IT_VSYNC] = "vsync", [IT_SCALE] = "scale", [IT_2D] = "layers_2d", [IT_HD] = "texture_pack", [IT_BLUR] = "motion_blur", [IT_VOLUME] = "volume", [IT_PAD] = "gamepad",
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

static int on_rail;   /* the arrows are on the section signs at the left, not on the rows */
static int hover = -1;   /* the section sign under the mouse, not chosen yet */
static int sel = IT_RESUME, exit_armed, dirty[IT_N];
static int reset_state;      /* Reset settings: 1 press again, 2 done */
static int by_keyboard;      /* the last action came from the keyboard: the bottom line names keys, not pad buttons */
static int settable(int i) { return ini_key[i] != 0; }
static int is_switch(int i) { return i == IT_VSYNC || i == IT_PAD || i == IT_RUMBLE || i == IT_GOD; }

/* where setting i stands among its *n choices (volume: percent of 100); -1 = none of them, *n = 0 for an action */
static int choice(int i, int *n) {
    switch (i) {
    case IT_WIDE: *n = WS_COUNT; return g_cfg.widescreen;
    case IT_ASPECT: *n = 2; return g_cfg.stretch;
    case IT_FILTER: *n = FILTER_COUNT; return g_cfg.filter;
    case IT_FULL: *n = FULL_COUNT; return gsgl_is_fullscreen();
    case IT_VSYNC: *n = 2; return g_cfg.vsync;
    case IT_SCALE: *n = gsgl_scale_max() + 1; return gsgl_scale_match() ? *n - 1 : gsgl_scale() - 1;
    case IT_MONITOR: *n = 2 + gsgl_monitor_count(); return monitor_index();
    case IT_2D: *n = 2; return g_cfg.scaled_2d;
    case IT_HD: *n = 2; return g_cfg.texture_pack;
    case IT_BLUR: *n = 2; return g_cfg.motion_blur;
    case IT_SKIP: *n = SKIP_COUNT; return g_cfg.skip_intro;
    case IT_VOLUME: *n = 100; return g_spu_volume;
    case IT_PAD: *n = 2; return g_cfg.gamepad;
    case IT_RUMBLE: *n = 2; return g_cfg.rumble;
    case IT_GOD: *n = 2; return g_cfg.god_mode;
    case IT_DEADZONE: *n = 9; return g_cfg.deadzone < 0 ? 0 : g_cfg.deadzone > 40 ? 8 : (g_cfg.deadzone + 4) / 5;
    case IT_PAD1: *n = 2; return g_cfg.pad1;
    case IT_PAD2: *n = 3; return g_cfg.pad2;
    }
    *n = 0; return 0;
}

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
    case IT_BLUR: snprintf(out, n, "%s", g_cfg.motion_blur ? "On" : "Off"); break;
    case IT_HD: { int texpack_count(void); snprintf(out, n, "%s", !g_cfg.texture_pack ? "Off" : texpack_count() ? "On" : "On (no pack found)"); break; }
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
    case IT_EXIT: snprintf(out, n, "%s", exit_armed == 2 ? "Not saved: press again" : exit_armed ? "Press again to exit" : ""); break;
    case IT_RESET: snprintf(out, n, "%s", reset_state == 2 ? "Done" : reset_state ? "Press again to reset" : ""); break;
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
    case IT_HD: snprintf(out, n, "%d", g_cfg.texture_pack); break;
    case IT_BLUR: snprintf(out, n, "%d", g_cfg.motion_blur); break;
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
    case IT_HD: g_cfg.texture_pack = !g_cfg.texture_pack; break;
    case IT_BLUR: g_cfg.motion_blur = !g_cfg.motion_blur; break;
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

/* setting i back to what a new installation has (recomplauncher.json) */
static void set_default(int i) {
    switch (i) {
    case IT_WIDE: g_cfg.widescreen = WS_OFF; break;
    case IT_ASPECT: g_cfg.stretch = 0; break;
    case IT_FILTER: g_cfg.filter = FILTER_SMOOTH; break;
    case IT_FULL: if (gsgl_is_fullscreen() != FULL_OFF) gsgl_set_fullscreen(FULL_OFF); break;
    case IT_VSYNC: g_cfg.vsync = 1; gsgl_recheck_vsync(); break;
    case IT_MONITOR: g_cfg.monitor[0] = 0; break;
    case IT_SCALE: gsgl_request_scale(2); break;
    case IT_2D: g_cfg.scaled_2d = 1; break;
    case IT_HD: g_cfg.texture_pack = 1; break;
    case IT_BLUR: g_cfg.motion_blur = 1; break;
    case IT_VOLUME: g_spu_volume = 100; break;
    case IT_PAD: g_cfg.gamepad = 1; break;
    case IT_RUMBLE: g_cfg.rumble = 1; break;
    case IT_GOD: g_cfg.god_mode = 0; break;
    case IT_DEADZONE: g_cfg.deadzone = -1; break;
    case IT_SKIP: g_cfg.skip_intro = SKIP_AFTER_FIRST; break;
    case IT_PAD1: g_cfg.pad1 = 0; break;
    case IT_PAD2: g_cfg.pad2 = 1; break;
    default: return;
    }
    dirty[i] = 1;
}

/* ---- the picture: the whole window, shapes drawn here, letters from GDI ---------------- */
static SRWLOCK lock = SRWLOCK_INIT;
static volatile LONG version = 1;
static void touched(void) { InterlockedIncrement(&version); }
int menu_version(void) { return (int)version; }

/* the picture for a window of cw x ch: its own size, or that shape at 1440 lines (8192 columns) at most: a larger one
   is scaled up and stays inside the Vulkan upload buffer */
void menu_size(int cw, int ch, int *w, int *h) {
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;
    double k = ch > 1440 ? 1440.0 / ch : 1.0;
    if (cw * k > 8192) k = 8192.0 / cw;
    *w = (int)(cw * k + 0.5); *h = (int)(ch * k + 0.5);
    if (*w < 1) *w = 1;
    if (*h < 1) *h = 1;
}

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
typedef struct { int sel, rail, hover, page, sel2, capture, keyboard; int at[IT_N], count[IT_N]; char val[IT_N][64]; char lab[IT_N][32]; char rm[RM_MAX][48]; } snap_t;
static snap_t snap;
static void snapshot(void) {
    static snap_t s;
    memset(&s, 0, sizeof s);                 /* zeroed past each string: compared whole below */
    s.sel = sel; s.rail = on_rail; s.hover = hover; s.page = page; s.sel2 = sel2; s.capture = capture; s.keyboard = by_keyboard;
    for (int i = 0; i < IT_N; i++) {
        value_text(i, s.val[i], sizeof s.val[i]); snprintf(s.lab[i], sizeof s.lab[i], "%s", row_label(i));
        s.at[i] = choice(i, &s.count[i]);
    }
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

/* Drawing: positions are in units of 1/720 of the window's height (less in a narrow window), from the corner of the
   centred content area. A colour is an RGB() value, which is also the picture's own byte order. */
#define C_TEXT RGB(214, 218, 226)
#define C_DIM RGB(180, 186, 198)
#define C_WHITE RGB(244, 245, 247)
#define C_DARK RGB(16, 18, 24)
#define C_OFF RGB(89, 96, 110)
#define C_PANEL RGB(29, 34, 48)
#define C_ACCENT RGB(238, 106, 130)      /* this game's colour */
enum { F_TITLE, F_BODY, F_BOLD, F_SMALL, F_N };
/* where things are, in those units: drawn and hit by the mouse from the same numbers */
enum { TOP = 140, ROW = 50, ROW_H = 46, RAIL = 56, SIGN = 66, GAP = 24, RM_TOP = 128, RM_ROW = 36, RM_H = 34, BAR_X = 218, BAR_W = 110 };
#define SIDE_W(cw) ((cw) >= 1000 ? 360.0f : 280.0f)
static void layout(int w, int h, float *u, float *ox, float *oy, float *cw) {   /* units, corner, width of the content */
    *u = (float)h / 720; if (*u > (float)w / 900) *u = (float)w / 900;
    float vw = (float)w / *u; *cw = vw - 80 < 1120 ? vw - 80 : 1120;
    *ox = (vw - *cw) / 2; *oy = ((float)h / *u - 720) / 2;
}
static volatile LONG less_at;            /* row << 16 | x of its "less" arrow, as last drawn: a click there lowers the value */
static u32 *px; static int pw, ph;       /* the picture being drawn */
static float unit, org_x, org_y;         /* pixels per unit; the content area's corner in units */
static HDC tdc; static HBITMAP tbmp; static u32 *tbits; static int tw, th; static HFONT font[F_N]; static float font_unit;

static void blend(u32 *d, u32 c, float cover) {
    int a = (int)(cover * 255 + 0.5f);
    if (a <= 0) return;
    if (a >= 255) { *d = c | 0xff000000u; return; }
    int keep = (int)(*d >> 24) * (255 - a) / 255, all = a + keep; u32 o = (u32)all << 24;
    for (int s = 0; s < 24; s += 8) o |= (u32)(((int)(c >> s & 255) * a + (int)(*d >> s & 255) * keep) / all) << s;
    *d = o;
}
/* a rectangle with corners of radius r, filled, or only its edge (ring units thick) */
static void rrect(float x, float y, float w, float h, float r, float ring, u32 c) {
    float x0 = (org_x + x) * unit, y0 = (org_y + y) * unit, hw = w * unit / 2, hh = h * unit / 2, cx = x0 + hw, cy = y0 + hh;
    r *= unit; ring *= unit;
    int ix0 = (int)floorf(x0) - 1, iy0 = (int)floorf(y0) - 1, ix1 = (int)ceilf(x0 + 2 * hw) + 1, iy1 = (int)ceilf(y0 + 2 * hh) + 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > pw) ix1 = pw;
    if (iy1 > ph) iy1 = ph;
    for (int j = iy0; j < iy1; j++) for (int i = ix0; i < ix1; i++) {
        float qx = fabsf(i + 0.5f - cx) - (hw - r), qy = fabsf(j + 0.5f - cy) - (hh - r);
        float ax = qx > 0 ? qx : 0, ay = qy > 0 ? qy : 0, in = qx > qy ? qx : qy;
        float d = sqrtf(ax * ax + ay * ay) + (in < 0 ? in : 0) - r;   /* distance to the edge, negative inside */
        if (ring > 0) d = fabsf(d + ring / 2) - ring / 2;
        blend(&px[(size_t)j * pw + i], c, d < -0.5f ? 1 : d > 0.5f ? 0 : 0.5f - d);
    }
}
static void circle(float cx, float cy, float r, float ring, u32 c) { rrect(cx - r, cy - r, 2 * r, 2 * r, r, ring, c); }
/* a line with round ends */
static void line(float xa, float ya, float xb, float yb, float thick, u32 c) {
    float ax = (org_x + xa) * unit, ay = (org_y + ya) * unit, bx = (org_x + xb) * unit, by = (org_y + yb) * unit, r = thick * unit / 2;
    float vx = bx - ax, vy = by - ay, len = vx * vx + vy * vy;
    int ix0 = (int)((ax < bx ? ax : bx) - r) - 1, iy0 = (int)((ay < by ? ay : by) - r) - 1;
    int ix1 = (int)((ax > bx ? ax : bx) + r) + 2, iy1 = (int)((ay > by ? ay : by) + r) + 2;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > pw) ix1 = pw;
    if (iy1 > ph) iy1 = ph;
    for (int j = iy0; j < iy1; j++) for (int i = ix0; i < ix1; i++) {
        float qx = i + 0.5f - ax, qy = j + 0.5f - ay, t = len > 0 ? (qx * vx + qy * vy) / len : 0;
        t = t < 0 ? 0 : t > 1 ? 1 : t; qx -= vx * t; qy -= vy * t;
        float d = sqrtf(qx * qx + qy * qy) - r;
        blend(&px[(size_t)j * pw + i], c, d < -0.5f ? 1 : d > 0.5f ? 0 : 0.5f - d);
    }
}

/* text: GDI draws it white on black into a small bitmap; its brightness is the ink. Returns the size in units */
#define TEXT_H 240
static int text_setup(void) {
    int w = pw, h = (int)(TEXT_H * unit) + 1;
    if (!tdc) { tdc = CreateCompatibleDC(NULL); if (!tdc) return 0; SetBkMode(tdc, TRANSPARENT); SetTextColor(tdc, RGB(255, 255, 255)); }
    if (!tbits || tw != w || th != h) {
        BITMAPINFO bi = { 0 };
        bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        u32 *bits = NULL; HBITMAP b = CreateDIBSection(tdc, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
        if (!b || !bits) { if (b) DeleteObject(b); return 0; }
        SelectObject(tdc, b);
        if (tbmp) DeleteObject(tbmp);
        tbmp = b; tbits = bits; tw = w; th = h;
    }
    if (font_unit != unit) {
        static const struct { int size, weight; } f[F_N] = { { 40, FW_SEMIBOLD }, { 23, FW_NORMAL }, { 23, FW_SEMIBOLD }, { 18, FW_NORMAL } };
        SelectObject(tdc, GetStockObject(SYSTEM_FONT));   /* a font in use cannot be deleted */
        for (int i = 0; i < F_N; i++) {
            if (font[i]) DeleteObject(font[i]);
            font[i] = CreateFontA(-(int)(f[i].size * unit + 0.5f), 0, 0, 0, f[i].weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, "Segoe UI");
        }
        font_unit = unit;
    }
    return 1;
}
static float text_w(int f, const char *s) {
    RECT r = { 0 }; SelectObject(tdc, font[f]);
    DrawTextA(tdc, s, -1, &r, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    return r.right / unit;
}
static float wrap_h(int f, const char *s, float w) {
    RECT r = { 0, 0, (int)(w * unit), 0 }; SelectObject(tdc, font[f]);
    DrawTextA(tdc, s, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    return r.bottom / unit;
}
#define ONE (DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS)
static void text(int f, const char *s, float x, float y, float w, float h, UINT how, u32 c) {
    int x0 = (int)((org_x + x) * unit + 0.5f), y0 = (int)((org_y + y) * unit + 0.5f), wd = (int)(w * unit), hd = (int)(h * unit + 0.5f);
    if (wd > tw) wd = tw;
    if (hd > th) hd = th;
    if (!s[0] || wd <= 0 || hd <= 0) return;
    for (int j = 0; j < hd; j++) memset(tbits + (size_t)j * tw, 0, (size_t)wd * 4);
    RECT r = { 0, 0, wd, hd }; SelectObject(tdc, font[f]);
    IntersectClipRect(tdc, 0, 0, wd, hd); DrawTextA(tdc, s, -1, &r, how | DT_NOPREFIX); SelectClipRgn(tdc, NULL);
    GdiFlush();
    for (int j = 0; j < hd; j++) for (int i = 0; i < wd; i++) {
        u32 ink = tbits[(size_t)j * tw + i] >> 8 & 255; int dx = x0 + i, dy = y0 + j;
        if (ink && dx >= 0 && dy >= 0 && dx < pw && dy < ph) blend(&px[(size_t)dy * pw + dx], c, ink / 255.0f);
    }
}

/* the tab's sign, about 28 units wide, around cx, cy */
static void tab_sign(int t, float cx, float cy, u32 c) {
    switch (t) {
    case TAB_GAME:
        rrect(cx - 15, cy - 9, 30, 19, 8, 2.4f, c);
        line(cx - 8, cy, cx - 2, cy, 2.2f, c); line(cx - 5, cy - 3, cx - 5, cy + 3, 2.2f, c);
        circle(cx + 5, cy + 2, 1.8f, 0, c); circle(cx + 9, cy - 2, 1.8f, 0, c); break;
    case TAB_DISPLAY: rrect(cx - 14, cy - 12, 28, 19, 3, 2.4f, c); line(cx, cy + 7, cx, cy + 12, 2.4f, c); line(cx - 6, cy + 12, cx + 6, cy + 12, 2.4f, c); break;
    case TAB_SOUND:
        for (int k = 0; k < 5; k++) { static const float len[5] = { 4, 9, 12, 7, 3 }; line(cx - 12 + 6 * k, cy - len[k], cx - 12 + 6 * k, cy + len[k], 2.8f, c); }
        break;
    case TAB_CONTROLS:
        for (int k = 0; k < 3; k++) {
            static const float knob[3] = { 5, -5, 3 }; float y = cy - 8 + 8 * k, kx = cx + knob[k];
            line(cx - 12, y, kx - 4, y, 2.2f, c); line(kx + 4, y, cx + 12, y, 2.2f, c); circle(kx, y, 3.6f, 2, c);
        }
        break;
    default: circle(cx, cy, 13, 2.4f, c); text(F_BOLD, "?", cx - 13, cy - 14, 26, 26, DT_CENTER | DT_VCENTER | DT_SINGLELINE, c); break;
    }
}

/* one hint of the bottom line: a key cap or a pad button's sign ("X" cross, "O" circle, "^" triangle), then what it does.
   Returns where the next one starts */
static float hint(float x, const char *cap, const char *cap2, const char *what) {
    float y = 655;
    for (int k = 0; k < 2; k++, cap = cap2) {
        if (!cap) break;
        float cx = x + 13, cy = y + 13;
        if (!strcmp(cap, "X") || !strcmp(cap, "O") || !strcmp(cap, "^")) {
            circle(cx, cy, 13, 1.6f, C_DIM);
            if (*cap == 'X') { line(cx - 4.5f, cy - 4.5f, cx + 4.5f, cy + 4.5f, 2, C_WHITE); line(cx - 4.5f, cy + 4.5f, cx + 4.5f, cy - 4.5f, 2, C_WHITE); }
            else if (*cap == 'O') circle(cx, cy, 6, 2, C_WHITE);
            else { line(cx, cy - 6.5f, cx - 6, cy + 4, 2, C_WHITE); line(cx, cy - 6.5f, cx + 6, cy + 4, 2, C_WHITE); line(cx - 6, cy + 4, cx + 6, cy + 4, 2, C_WHITE); }
            x += 32;
        } else {
            float w = text_w(F_SMALL, cap) + 16; if (w < 26) w = 26;
            rrect(x, y, w, 26, 6, 1.6f, C_DIM); text(F_SMALL, cap, x, y, w, 25, DT_CENTER | DT_VCENTER | DT_SINGLELINE, C_WHITE);
            x += w + 6;
        }
    }
    float w = text_w(F_SMALL, what) + 4;
    text(F_SMALL, what, x + 2, y, w, 25, DT_SINGLELINE | DT_VCENTER, C_DIM);
    return x + w + 24;
}

/* the right side of a setting's row: a switch, or its value between two arrows on the chosen row */
static void row_value(const snap_t *sn, int i, float right, float y, float h, float room) {
    int on = i == sn->sel && !sn->rail; u32 c = on ? C_DARK : C_WHITE; float cy = y + h / 2;
    if (is_switch(i)) {
        int yes = sn->at[i] == 1;
        rrect(right - 46, cy - 13, 46, 26, 13, 0, yes ? C_ACCENT : C_OFF);
        circle(yes ? right - 13 : right - 33, cy, 9, 0, RGB(255, 255, 255));
        return;
    }
    if (!settable(i)) {
        if (sn->val[i][0]) text(F_BODY, sn->val[i], right - room, y, room, h - 2, ONE | DT_RIGHT, c);
        else if (i == IT_REMAP || i == IT_KEYS || i == IT_ABOUT) { line(right - 9, cy - 6, right - 3, cy, 2.2f, c); line(right - 3, cy, right - 9, cy + 6, 2.2f, c); }
        return;
    }
    float w = text_w(F_BODY, sn->val[i]) + 2, max = room - 44;
    if (w > max) w = max;
    float x = right - (on ? 22 : 0) - w;
    text(F_BODY, sn->val[i], x, y, w, h - 2, ONE | DT_RIGHT, c);
    if (on) {
        line(right - 9, cy - 6, right - 3, cy, 2.2f, c); line(right - 3, cy, right - 9, cy + 6, 2.2f, c);
        x -= 22; InterlockedExchange(&less_at, i << 16 | (int)x); line(x + 9, cy - 6, x + 3, cy, 2.2f, c); line(x + 3, cy, x + 9, cy + 6, 2.2f, c);
    }
    if (i == IT_VOLUME) {
        x = right - BAR_X;            /* a fixed place: the bar must not move with the number */
        rrect(x, cy - 3, BAR_W, 6, 3, 0, C_OFF);
        if (sn->at[i] > 0) rrect(x, cy - 3, BAR_W * sn->at[i] / 100.0f, 6, 3, 0, C_ACCENT);
    }
}

static const char *const tab_help[TAB_N] = {
    "Resume, cheats, resetting and leaving the game.", "The window, sharpness and shape of the picture.", "How loud the game is.",
    "Gamepads, button layouts, keyboard and mouse.", "The log for problem reports, and the version.",
};

static void draw_main(const snap_t *sn, float cw) {
    int s = sn->sel, t = tab_of(s); const float top = TOP, gap = GAP, rail = RAIL;
    float side = SIDE_W(cw), rx = rail + gap, rw = cw - rx - side - gap, sx = cw - side;
    for (int k = 0; k < TAB_N; k++) {
        float y = top + SIGN * k;
        if (k == t) rrect(0, y, rail, rail, 16, 0, sn->rail ? C_WHITE : C_ACCENT);
        else if (k == sn->hover) rrect(0, y, rail, rail, 16, 0, C_OFF);
        tab_sign(k, rail / 2, y + rail / 2, k == t ? C_DARK : k == sn->hover ? C_WHITE : C_DIM);
    }
    for (int i = tab_first[t]; i < tab_first[t + 1]; i++) {
        float y = top + ROW * (float)(i - tab_first[t]), h = ROW_H; int on = i == s && !sn->rail;
        if (on) rrect(rx, y, rw, h, 14, 0, C_WHITE);
        float lw = text_w(on ? F_BOLD : F_BODY, sn->lab[i]) + 4;
        text(on ? F_BOLD : F_BODY, sn->lab[i], rx + 18, y, lw, h - 2, DT_SINGLELINE | DT_VCENTER,
             i == IT_EXIT ? on ? RGB(176, 32, 40) : RGB(255, 140, 130) : on ? C_DARK : C_TEXT);
        row_value(sn, i, rx + rw - 18, y, h, rw - 36 - lw - 10);
    }
    int kb = sn->keyboard; float x;
    if (sn->rail) {   /* what the section holds */
        float in = side - 48, hh = wrap_h(F_SMALL, tab_help[t], in);
        rrect(sx, top, side, 24 + 44 + 34 + hh + 24, 18, 0, C_PANEL);
        tab_sign(t, sx + 24 + 15, top + 24 + 15, C_ACCENT);
        text(F_BOLD, tab_name[t], sx + 24, top + 68, in, 32, ONE, C_WHITE);
        text(F_SMALL, tab_help[t], sx + 24, top + 102, in + 1, hh + 2, DT_WORDBREAK, C_TEXT);
        x = hint(0, "Up", "Down", "Section"); x = hint(x, "Right", NULL, "Open"); hint(x, kb ? "Esc" : "O", NULL, "Resume");
        return;
    }
    /* what the chosen row does */
    const char *v = sn->val[s]; int n = settable(s) && s != IT_VOLUME ? sn->count[s] : 0;
    float in = side - 48, hh = wrap_h(F_SMALL, help[s], in), vh = v[0] ? wrap_h(F_BODY, v, in) + 8 : 0;
    float nh = wrap_h(F_BOLD, sn->lab[s], in);
    rrect(sx, top, side, 24 + 34 + 10 + nh + 6 + vh + hh + (n ? 24 : 0) + 24, 18, 0, C_PANEL);
    float y = top + 24;
    tab_sign(t, sx + 24 + 15, y + 15, C_ACCENT); y += 44;
    text(F_BOLD, sn->lab[s], sx + 24, y, in + 1, nh + 2, DT_WORDBREAK, C_WHITE); y += nh + 6;
    if (v[0]) { text(F_BODY, v, sx + 24, y, in + 1, vh, DT_WORDBREAK, C_ACCENT); y += vh; }
    text(F_SMALL, help[s], sx + 24, y, in + 1, hh + 2, DT_WORDBREAK, C_TEXT); y += hh + 18;
    float pip = n ? (in - 6 * (float)(n - 1)) / (float)n : 0; if (pip > 26) pip = 26;
    for (int k = 0; k < n; k++) rrect(sx + 24 + (pip + 6) * (float)k, y, pip, 5, 2.5f, 0, k == sn->at[s] ? C_ACCENT : C_OFF);

    x = hint(0, kb ? "Q" : "L1", kb ? "E" : "R1", "Section");
    x = hint(x, kb ? "Enter" : "X", NULL, "Select");
    x = hint(x, kb ? "Esc" : "O", NULL, s == IT_RESUME ? "Resume" : "Back");
    if (settable(s)) x = hint(x, kb ? "Del" : "^", NULL, "Default");
    if (s == IT_RESUME) hint(x, "Left", NULL, "Sections");
}

/* the remap pages, two columns: the action on the left of each, its button on the right */
static void draw_remap(const snap_t *sn, float cw) {
    int first = rm_first(sn->page), rows = rm_rows(sn->page), n = rm_n(sn->page); float col = (cw - 24) / 2;
    for (int i = 0; i < n; i++) {
        int right = i / rows; float x = (float)right * (col + 24), y = RM_TOP + RM_ROW * (float)(i % rows); int on = i == sn->sel2;
        if (on) rrect(x, y, col, RM_H, 10, 0, C_WHITE);
        const char *l = i == RM_BACK ? "Back" : i == RM_RESET ? "Reset to defaults" : i >= first ? cfg_action_label(i - first) :
                        i == KM_LOOK ? "Mouse look" : "Mouse speed";
        float lw = text_w(F_SMALL, l) + 4;
        text(F_SMALL, l, x + 14, y, lw, 33, DT_SINGLELINE | DT_VCENTER, on ? C_DARK : i < first && i <= RM_RESET ? C_ACCENT : C_TEXT);
        if (on && sn->page == 3 && i == KM_SPEED) {   /* arrows for the mouse, as on the main page */
            float r = x + col - 14, cy = y + RM_H / 2, w = text_w(F_SMALL, sn->rm[i]) + 2, a = r - 22 - w - 22;
            line(r - 9, cy - 5, r - 4, cy, 2, C_DARK); line(r - 4, cy, r - 9, cy + 5, 2, C_DARK);
            line(a + 9, cy - 5, a + 4, cy, 2, C_DARK); line(a + 4, cy, a + 9, cy + 5, 2, C_DARK);
            text(F_SMALL, sn->rm[i], r - 22 - w, y, w, 33, ONE | DT_RIGHT, C_DARK);
            InterlockedExchange(&less_at, (IT_N + i) << 16 | (int)a);
            continue;
        }
        text(F_SMALL, sn->rm[i], x + 14 + lw + 8, y, col - 36 - lw, 33, ONE | DT_RIGHT, on ? sn->capture ? RGB(176, 32, 40) : C_DARK : C_WHITE);
    }
    int kb = sn->keyboard; float x = 0;
    if (sn->capture) {
        const char *m = sn->page == 3 ? "Press the key or mouse button to use" : "Press the pad button, trigger or stick direction to use";
        float w = text_w(F_SMALL, m) + 4; text(F_SMALL, m, 0, 655, w, 25, DT_SINGLELINE | DT_VCENTER, C_ACCENT);
        hint(w + 24, "Esc", NULL, "Cancel");
        return;
    }
    if (sn->page == 3 && (sn->sel2 == KM_LOOK || sn->sel2 == KM_SPEED)) { x = hint(x, "Left", "Right", "Change"); x = hint(x, kb ? "Del" : "^", NULL, "Default"); }
    else x = hint(x, kb ? "Enter" : "X", NULL, sn->sel2 < first ? "Select" : "Rebind");
    if (sn->sel2 >= first) x = hint(x, kb ? "Del" : "^", NULL, "Clear");
    hint(x, kb ? "Esc" : "O", NULL, "Back");
}

/* pix: w x h pixels (menu_size), top row first, RGBA in memory order, alpha not multiplied in */
void menu_render(u32 *pix, int w, int h) {
    px = pix; pw = w; ph = h;
    float cw; layout(w, h, &unit, &org_x, &org_y, &cw);
    if (!text_setup()) { memset(pix, 0, (size_t)w * h * 4); touched(); return; }   /* out of memory: a new version, so the renderer asks again (Codex) */
    for (size_t k = 0; k < (size_t)w * h; k++) pix[k] = RGB(11, 13, 18) | 195u << 24;   /* the game shows through, dimmed */
    static snap_t sn;
    AcquireSRWLockShared(&lock);
    sn = snap;
    ReleaseSRWLockShared(&lock);
    text(F_SMALL, "Tenchu: Fatal Shadows", 0, 36, 500, 26, ONE, C_DIM);
    text(F_TITLE, sn.page == 1 ? "Remap controller" : sn.page == 3 ? "Remap keyboard and mouse" : sn.page == 2 ? "About" : tab_name[tab_of(sn.sel)],
         0, 60, cw - 120, 56, ONE, C_WHITE);
    float px0 = cw - text_w(F_SMALL, "Paused") - 4;
    text(F_SMALL, "Paused", px0, 36, cw - px0, 26, ONE, C_DIM);
    line(px0 - 18, 44, px0 - 18, 55, 3, C_DIM); line(px0 - 11, 44, px0 - 11, 55, 3, C_DIM);
    if (sn.page == 2) {
        char ver[64]; snprintf(ver, sizeof ver, "Version: %s", app_version());
        for (int i = -1; i < (int)(sizeof about / sizeof about[0]); i++)
            text(F_SMALL, i < 0 ? ver : about[i], 0, 140 + 34 * (float)(i + 1), cw, 32, ONE, i < 0 ? C_ACCENT : C_TEXT);
        hint(0, sn.keyboard ? "Esc" : "O", NULL, "Back");
    } else if (sn.page) draw_remap(&sn, cw);
    else draw_main(&sn, cw);
    menu_dump(pix, w, h);
}

/* ---- input --------------------------------------------------------------------------- */
enum { A_NONE, A_UP, A_DOWN, A_LEFT, A_RIGHT, A_OK, A_BACK, A_CLEAR, A_PREV, A_NEXT, A_CLOSE };   /* A_CLOSE: Select+Start, closes from anywhere */
static int keyq[16], nkeys;
static int arrow_fresh[4];   /* this menu saw a fresh press of that arrow: only then does holding it repeat (a key held
                                in play when the menu opened by itself, a pad unplugged, must not scroll the rows) */
static int unplug_open;      /* pad.c asked for this opening: actions wait 300 ms */

/* from the window procedure: 1 = the menu took the key */
int menu_on_key(WPARAM vk, LPARAM l) {
    int repeat = (l >> 30) & 1;           /* auto-repeat of a held key */
    if (!g_menu_open) {
        if (vk == VK_ESCAPE) { if (!repeat) { open_request = 1; by_keyboard = 1; } return 1; }
        return 0;
    }
    if (repeat && (vk == VK_ESCAPE || vk == VK_RETURN || vk == VK_SPACE || vk == VK_BACK || vk == VK_DELETE || vk == 'Q' || vk == 'E')) return 1;   /* arrows repeat */
    if (vk >= VK_LEFT && vk <= VK_DOWN) {   /* VK_LEFT, VK_UP, VK_RIGHT, VK_DOWN are 0x25..0x28 */
        if (!repeat) arrow_fresh[vk - VK_LEFT] = 1;
        else if (!arrow_fresh[vk - VK_LEFT]) return 1;
    }
    int a = vk == VK_UP ? A_UP : vk == VK_DOWN ? A_DOWN : vk == VK_LEFT ? A_LEFT : vk == VK_RIGHT ? A_RIGHT :
            vk == VK_RETURN || vk == VK_SPACE ? A_OK : vk == VK_ESCAPE || vk == VK_BACK ? A_BACK : vk == VK_DELETE ? A_CLEAR :
            vk == 'Q' ? A_PREV : vk == 'E' ? A_NEXT : A_NONE;
    if (a != A_NONE) by_keyboard = 1;
    if (a != A_NONE && nkeys < 16) keyq[nkeys++] = a;
    return 1;
}

/* the mouse, from the window procedure (this thread): a move (click 0), left (1) or right (2) click at x, y of a client area w x h. It waits
   in the key queue, so it keeps its place among the keys: A_MOUSE | click | y + 4096 | x + 4096, in menu units */
#define A_MOUSE (1 << 30)
#define A_CLICK (1 << 28)
#define A_RCLICK (1 << 29)   /* right: the value before, less volume */
static float mouse_cw; static DWORD mouse_pos;
static void queue_mouse(int click, int x, int y, int w, int h) {
    if (w < 1 || h < 1) return;
    int tw, th; menu_size(w, h, &tw, &th);   /* the picture's own size, as menu_render has it */
    float u, ox, oy; layout(tw, th, &u, &ox, &oy, &mouse_cw);
    int mx = (int)floorf((float)x * tw / w / u - ox) + 4096, my = (int)floorf((float)y * th / h / u - oy) + 4096;
    if (mx < 0 || mx > 16383 || my < 0 || my > 16383) return;
    int a = A_MOUSE | (click == 1 ? A_CLICK : click ? A_RCLICK : 0) | my << 14 | mx;
    by_keyboard = 1;
    if (nkeys && keyq[nkeys - 1] & A_MOUSE && !(keyq[nkeys - 1] & (A_CLICK | A_RCLICK))) keyq[nkeys - 1] = a;   /* only the last move counts */
    else if (nkeys < 16) keyq[nkeys++] = a;
}
void menu_on_mouse(int click, int x, int y, int w, int h) {
    DWORD at = GetMessagePos();
    if (!g_menu_visible || (!click && at == mouse_pos)) return;   /* Windows also sends moves when only the window changed */
    mouse_pos = at;
    queue_mouse(click, x, y, w, h);
}

/* pad: newly pressed buttons, held d-pad repeats */
#define XB_UP 0x0001
#define XB_DOWN 0x0002
#define XB_LEFT 0x0004
#define XB_RIGHT 0x0008
#define XB_START 0x0010
#define XB_BACK 0x0020
#define XB_LB 0x0100
#define XB_RB 0x0200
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
    if (now & XB_Y && !(now & dirs) && n < max) out[n++] = A_CLEAR;
    if (now & XB_LB && n < max) out[n++] = A_PREV;
    if (now & XB_RB && n < max) out[n++] = A_NEXT;
    if ((CHORD(b2[0]) || CHORD(b2[1])) && now & (XB_BACK | XB_START) && n < max) out[n++] = A_CLOSE;
    else if (now & XB_B && n < max) out[n++] = A_BACK;
    if (n) by_keyboard = 0;
    return n;
}

static int held_any(void) {
    int b = pad_menu_buttons() & (XB_UP | XB_DOWN | XB_LEFT | XB_RIGHT | XB_START | XB_BACK | XB_LB | XB_RB | XB_A | XB_B | XB_Y);
    if (b || pad_owned_active()) return 1;   /* any pad input the game would see, triggers and sticks too */
    if (!gsgl_has_focus()) return 0;
    static const int vk[] = { VK_ESCAPE, VK_RETURN, VK_SPACE, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_BACK, VK_DELETE, 'Q', 'E', VK_LBUTTON, VK_RBUTTON };
    for (unsigned k = 0; k < sizeof vk / sizeof vk[0]; k++) if (GetAsyncKeyState(vk[k]) & 0x8000) return 1;
    return 0;
}

static void go(int i) { sel = i; exit_armed = reset_state = 0; }
static void move(int d) {   /* up / down inside the tab */
    int t = tab_of(sel), a = tab_first[t], n = tab_first[t + 1] - a;
    go(a + (sel - a + d + n) % n);
}
static void move_tab(int d) { go(tab_first[(tab_of(sel) + d + TAB_N) % TAB_N]); }

/* between the rows and the section signs. A direction still held must be pressed again: it would go on to change a
   section or a value there */
static void to_rail(int on) { on_rail = on; go(sel); memset(arrow_fresh, 0, sizeof arrow_fresh); rep_armed = 0; }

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

static void mouse_default(int i) { if (i == KM_LOOK) g_cfg.mouse_look = 1; else g_cfg.mouse_sens = 4; key_dirty = 1; }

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
        if (page == 3 && (sel2 == KM_LOOK || sel2 == KM_SPEED)) mouse_default(sel2);
        else if (sel2 >= first) { int *m = page == 3 ? g_cfg.keys[sel2 - first] : g_cfg.padmap[sel2 - first]; m[0] = m[1] = 0; *changed = 1; }   /* 0 = none in both */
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

/* a mouse action: moves the choice to what is under it and returns what a click does there; other actions pass through */
static int mouse_act(int a) {
    if (!(a & A_MOUSE)) { if (a != A_NONE) hover = -1; return a; }
    int click = a & A_CLICK, back = a & A_RCLICK, x = (a & 16383) - 4096, y = (a >> 14 & 16383) - 4096;
    hover = -1;
    LONG less = less_at; int lx = less & 0xffff, lrow = less >> 16, on_less = x >= lx - 10 && x < lx + 22;
    if (page == 1 || page == 3) {
        int rows = rm_rows(page), col = (int)(mouse_cw - 24) / 2, c = x >= col + 24, r = (y - RM_TOP) / RM_ROW, i = c * rows + r;
        if (x < 0 || x >= 2 * col + 24 || (!c && x >= col) || y < RM_TOP || (y - RM_TOP) % RM_ROW >= RM_H || r >= rows || i >= rm_n(page)) return A_NONE;
        int was = i == sel2;   /* only then its arrows are drawn */
        sel2 = i;
        if (back) return page == 3 && (i == KM_LOOK || i == KM_SPEED) ? A_LEFT : A_NONE;
        return !click ? A_NONE : page == 3 && was && lrow == IT_N + i && on_less ? A_LEFT : A_OK;
    }
    if (page) return click ? A_BACK : A_NONE;   /* About */
    if (y < TOP) return A_NONE;
    if (x >= 0 && x < RAIL) {
        int t = (y - TOP) / SIGN;
        if (t >= TAB_N || (y - TOP) % SIGN >= RAIL) return A_NONE;
        hover = t;
        if (click) { if (t != tab_of(sel)) go(tab_first[t]); to_rail(1); hover = -1; }
        return A_NONE;
    }
    int t = tab_of(sel), i = tab_first[t] + (y - TOP) / ROW, right = (int)(mouse_cw - SIDE_W(mouse_cw)) - GAP;
    if (x < RAIL + GAP || x >= right || (y - TOP) % ROW >= ROW_H || i >= tab_first[t + 1]) return A_NONE;
    int was = i == sel && !on_rail;   /* only then its arrows are drawn */
    if (!was) { on_rail = 0; go(i); }   /* not on every move: it would take back "Press again" */
    if (back) return settable(i) ? A_LEFT : A_NONE;   /* Left on Resume would go to the section signs */
    if (!click) return A_NONE;
    if (i == IT_VOLUME && x >= right - 18 - BAR_X - 6 && x < right - 18 - BAR_X + BAR_W + 6) {   /* on the bar: that volume, in tens */
        int v = ((x - (right - 18 - BAR_X)) * 10 + BAR_W / 2) / BAR_W * 10; v = v < 0 ? 0 : v > 100 ? 100 : v;
        if (v != g_spu_volume) { g_spu_volume = v; dirty[i] = 1; }
        return A_NONE;
    }
    return settable(i) && !is_switch(i) && was && lrow == i && on_less ? A_LEFT : A_OK;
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
    on_rail = 0; hover = -1; go(IT_RESUME);
    { POINT p; if (GetCursorPos(&p)) mouse_pos = (DWORD)MAKELONG(p.x, p.y); }   /* where it lies chooses nothing until it moves */
    copylog_state = 0; nkeys = 0; page = 0; capture = 0;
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
        for (int k = 0; k < n; k++) if (act[k] == A_CLOSE) { page = n = 0; done = 1; }   /* before the others: Up in the same poll must not drop it */
        if (page == 2) {
            for (int k = 0; k < n; k++) { int a = mouse_act(act[k]); if (a == A_OK || a == A_BACK) { page = 0; break; } }
            n = 0;
        }
        if (page) {
            for (int k = 0; k < n && !capture && page != 2; k++) if (remap_action(mouse_act(act[k]))) { page = 0; break; }
            n = 0;
        }
        for (int k = 0; k < n && !done; k++) {
            int a = mouse_act(act[k]);
            if (on_rail) {   /* the section signs: up and down choose, right or OK goes to the rows */
                if (a == A_UP || a == A_PREV) move_tab(-1);
                else if (a == A_DOWN || a == A_NEXT) move_tab(1);
                else if (a == A_RIGHT || a == A_OK) { to_rail(0); n = 0; }
                else if (a == A_BACK) done = 1;
                continue;
            }
            /* only Back leaves the rows; on Resume Back closes the menu, so there Left goes to the section signs */
            if (a == A_LEFT && sel == IT_RESUME) { to_rail(1); n = 0; break; }
            switch (a) {
            case A_UP: move(-1); break;
            case A_DOWN: move(1); break;
            case A_LEFT: case A_RIGHT: change(sel, a == A_LEFT ? -1 : 1); break;
            case A_PREV: move_tab(-1); break;
            case A_NEXT: move_tab(1); break;
            case A_CLEAR: set_default(sel); break;
            case A_BACK:   /* one level back: the section signs first; from Resume, where the menu opens, out */
                if (sel == IT_RESUME) done = 1; else { to_rail(1); n = 0; }
                break;
            case A_OK:
                if (sel == IT_RESUME) done = 1;
                else if (sel == IT_REMAP) { page = 1; sel2 = rm_first(1); n = 0; }   /* a second click must not hit a page not drawn yet (Codex) */
                else if (sel == IT_KEYS) { page = 3; sel2 = rm_first(3); n = 0; }
                else if (sel == IT_ABOUT) { page = 2; n = 0; }
                else if (sel == IT_LOGS) open_log_folder();
                else if (sel == IT_COPYLOG) copylog_state = copy_log();
                else if (sel == IT_RESET) {
                    if (reset_state == 1) { for (int i = 0; i < IT_N; i++) set_default(i); mouse_default(KM_LOOK); mouse_default(KM_SPEED); LOG("menu: settings reset\n"); reset_state = 2; }
                    else { reset_state = 1; n = 0; }   /* show it before a further press counts (Codex) */
                }
                else if (sel == IT_EXIT) {
                    /* a failed save is shown first; a second press after that exits anyway (Codex) */
                    if (exit_armed) {
                        if (exit_armed == 1 && menu_save_pending() < 0) {   /* show it before any further press counts (Codex) */
                            exit_armed = 2; LOG("menu: settings not saved, exit asked again\n"); n = 0; break;
                        }
                        LOG("menu: exit\n"); pad_rumble_stop(); exit(0);
                    }
                    exit_armed = 1; n = 0;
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
   feed it one key every 4 passes: up down left right ok back close clear prev next; k<code> holds that virtual key for 4 passes (binding);
   m<x>x<y> moves the mouse there, c<x>x<y> clicks there, r<x>x<y> with the right button (pixels of the window) */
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
                !strncmp(p, "right", 5) ? A_RIGHT : !strncmp(p, "ok", 2) ? A_OK : !strncmp(p, "back", 4) ? A_BACK : !strncmp(p, "close", 5) ? A_CLOSE : !strncmp(p, "clear", 5) ? A_CLEAR :
                !strncmp(p, "prev", 4) ? A_PREV : !strncmp(p, "next", 4) ? A_NEXT : *p == 'k' ? 1000 + atoi(p + 1) : A_NONE;
        int x, y; if (a == A_NONE && (*p == 'm' || *p == 'c' || *p == 'r') && sscanf(p + 1, "%dx%d", &x, &y) == 2) a = A_MOUSE | (*p == 'c' ? A_CLICK : *p == 'r' ? A_RCLICK : 0) | (y & 16383) << 14 | (x & 16383);
        if (a != A_NONE) test_keys[ntest++] = a;
        p = strchr(p, ',');
    }
    LOG("menu: test at frame %llu with %d keys\n", (unsigned long long)test_at, ntest);
}
/* run_menu asks for the next scripted key (A_NONE: none this pass) */
void gsgl_client_size(int *w, int *h);
static int test_next(void) {
    static int pass;
    if (++pass % 4) return A_NONE;
    test_vk = 0;
    if (test_pos >= ntest) return A_NONE;
    int a = test_keys[test_pos++];
    if (a & A_MOUSE) { int w, h; gsgl_client_size(&w, &h); queue_mouse(a & A_CLICK ? 1 : a & A_RCLICK ? 2 : 0, a & 16383, a >> 14 & 16383, w, h); return A_NONE; }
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
    if (combo && !combo_prev) { open_request = 1; by_keyboard = 0; }
    combo_prev = combo;
    if (!open_request) return;
    open_request = 0;
    run_menu();
    pad_menu_buttons2(b2); combo_prev = CHORD(b2[0]) || CHORD(b2[1]);
}
