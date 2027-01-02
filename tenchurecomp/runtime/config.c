/* wrc.ini reader (see config.h). Format: `name = value` lines, # or ; comments. */
#include "rt.h"
#include "config.h"
int g_gs_thread_cfg = 1;   /* gsthread.c: 0 = graphics on the EE thread */
#include <ctype.h>
#include <stdlib.h>
#include <windows.h>
#include <io.h>

#define KEY_DEFAULTS { \
        [CFG_UP] = { VK_UP }, [CFG_DOWN] = { VK_DOWN }, [CFG_LEFT] = { VK_LEFT }, [CFG_RIGHT] = { VK_RIGHT }, \
        [CFG_START] = { VK_RETURN }, [CFG_SELECT] = { VK_BACK, VK_RSHIFT }, \
        [CFG_CROSS] = { 'K', VK_SPACE }, [CFG_CIRCLE] = { 'L' }, [CFG_SQUARE] = { 'J' }, [CFG_TRIANGLE] = { 'I' }, \
        [CFG_L1] = { 'Q' }, [CFG_R1] = { 'E' }, [CFG_L2] = { '1' }, [CFG_R2] = { '3' }, \
        [CFG_L3] = { 'Z' }, [CFG_R3] = { 'C' }, \
        [CFG_LS_UP] = { 'W' }, [CFG_LS_DOWN] = { 'S' }, [CFG_LS_LEFT] = { 'A' }, [CFG_LS_RIGHT] = { 'D' }, \
        [CFG_RS_UP] = { VK_NUMPAD8 }, [CFG_RS_DOWN] = { VK_NUMPAD2 }, [CFG_RS_LEFT] = { VK_NUMPAD4 }, [CFG_RS_RIGHT] = { VK_NUMPAD6 }, \
    }
bmx2_cfg g_cfg = {
    .scale = 0, .window_w = 0, .window_h = 0, .fullscreen = 0, .stretch = 0, .filter = FILTER_SMOOTH, .scaled_2d = 1, .texture_pack = 1, .motion_blur = 1, .texture_memory = 2048,
    .frame_limit = 1, .vsync = 1, .gamepad = 1, .deadzone = -1, .pad2 = 1, .rumble = 1, .mouse_look = 1, .mouse_sens = 4,
    .keys = KEY_DEFAULTS,
#define PAD_DEFAULTS { \
        [CFG_UP] = { PS_DUP }, [CFG_DOWN] = { PS_DDOWN }, [CFG_LEFT] = { PS_DLEFT }, [CFG_RIGHT] = { PS_DRIGHT }, \
        [CFG_START] = { PS_START }, [CFG_SELECT] = { PS_BACK }, [CFG_CROSS] = { PS_A }, [CFG_CIRCLE] = { PS_B }, \
        [CFG_SQUARE] = { PS_X }, [CFG_TRIANGLE] = { PS_Y }, [CFG_L1] = { PS_LB }, [CFG_R1] = { PS_RB }, \
        [CFG_L2] = { PS_LT }, [CFG_R2] = { PS_RT }, [CFG_L3] = { PS_LS }, [CFG_R3] = { PS_RS }, \
        [CFG_LS_UP] = { PS_LSU }, [CFG_LS_DOWN] = { PS_LSD }, [CFG_LS_LEFT] = { PS_LSL }, [CFG_LS_RIGHT] = { PS_LSR }, \
        [CFG_RS_UP] = { PS_RSU }, [CFG_RS_DOWN] = { PS_RSD }, [CFG_RS_LEFT] = { PS_RSL }, [CFG_RS_RIGHT] = { PS_RSR } }
    .padmap = PAD_DEFAULTS,
};

/* ---- Xbox controller bindings ---------------------------------------------------- */
static const int pad_default[CFG_NKEYS][2] = PAD_DEFAULTS;
static const int key_default[CFG_NKEYS][2] = KEY_DEFAULTS;
void cfg_key_defaults(void) { memcpy(g_cfg.keys, key_default, sizeof key_default); g_cfg.mouse_look = 1; g_cfg.mouse_sens = 4; }
void cfg_pad_defaults(void) { memcpy(g_cfg.padmap, pad_default, sizeof pad_default); }
static const char *const src_name[PS_N] = {
    "none", "a", "b", "x", "y", "lb", "rb", "lt", "rt", "back", "start", "ls", "rs",
    "dpad_up", "dpad_down", "dpad_left", "dpad_right",
    "lstick_up", "lstick_down", "lstick_left", "lstick_right",
    "rstick_up", "rstick_down", "rstick_left", "rstick_right",
};
static const char *const src_label[PS_N] = {
    /* shown with PlayStation names, as the game and its manual name them: by the button's place, so an
       Xbox A is Cross and a Switch B is Cross */
    "-", "Cross", "Circle", "Square", "Triangle", "L1", "R1", "L2", "R2", "Select", "Start", "L3", "R3",
    "D-pad up", "D-pad down", "D-pad left", "D-pad right",
    "Left stick up", "Left stick down", "Left stick left", "Left stick right",
    "Right stick up", "Right stick down", "Right stick left", "Right stick right",
};
static const char *const ctl_label[CFG_NKEYS] = {
    "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Start", "Select", "Cross", "Circle",
    "Square", "Triangle", "L1", "R1", "L2", "R2", "L3", "R3",
    "Left stick up", "Left stick down", "Left stick left", "Left stick right",
    "Right stick up", "Right stick down", "Right stick left", "Right stick right",
};
/* what each control does in the game's default configuration (the manual's table; R3 from a player's list, L3 has none) */
static const char *const action_label[CFG_NKEYS] = {
    "Grappling hook", "Potion", "Select item left", "Select item right", "Pause", "Map", "Jump / Confirm", "Guard / Back",
    "Attack", "Use item", "Manual camera", "Stealth", "Select item", "Strafe / Lock on", "L3", "Sticky bomb",
    "Move forward", "Move back", "Move left", "Move right",
    "Camera up", "Camera down", "Camera left", "Camera right",
};
const char *cfg_action_label(int b) { return b >= 0 && b < CFG_NKEYS ? action_label[b] : "?"; }
const char *cfg_source_name(int s) { return s > 0 && s < PS_N ? src_name[s] : "none"; }
const char *cfg_source_label(int s) { return s > 0 && s < PS_N ? src_label[s] : "-"; }
const char *cfg_control_label(int b) { return b >= 0 && b < CFG_NKEYS ? ctl_label[b] : "?"; }
static int parse_source(const char *s) {
    for (int k = 0; k < PS_N; k++) if (!_stricmp(s, src_name[k])) return k;
    return -1;
}

static const char *const key_setting[CFG_NKEYS] = {
    "key_up", "key_down", "key_left", "key_right", "key_start", "key_select", "key_cross", "key_circle",
    "key_square", "key_triangle", "key_l1", "key_r1", "key_l2", "key_r2", "key_l3", "key_r3",
    "key_lstick_up", "key_lstick_down", "key_lstick_left", "key_lstick_right",
    "key_rstick_up", "key_rstick_down", "key_rstick_left", "key_rstick_right",
};
const char *cfg_pad_key(int b) {
    static char k[CFG_NKEYS][32];
    if (b < 0 || b >= CFG_NKEYS) return "pad_none";
    if (!k[b][0]) snprintf(k[b], sizeof k[b], "pad_%s", key_setting[b] + 4);
    return k[b];
}
void cfg_pad_value(int b, char *out, int n) {
    int a = g_cfg.padmap[b][0], c = g_cfg.padmap[b][1];
    if (c) snprintf(out, n, "%s,%s", cfg_source_name(a), cfg_source_name(c));
    else snprintf(out, n, "%s", cfg_source_name(a));
}

static const struct { const char *name; int vk; const char *label; } key_names[] = {
    { "up", VK_UP, "Up arrow" }, { "down", VK_DOWN, "Down arrow" }, { "left", VK_LEFT, "Left arrow" }, { "right", VK_RIGHT, "Right arrow" },
    { "enter", VK_RETURN, "Enter" }, { "backspace", VK_BACK, "Backspace" }, { "tab", VK_TAB, "Tab" }, { "space", VK_SPACE, "Space" },
    { "lshift", VK_LSHIFT, "Left Shift" }, { "rshift", VK_RSHIFT, "Right Shift" }, { "lctrl", VK_LCONTROL, "Left Ctrl" },
    { "rctrl", VK_RCONTROL, "Right Ctrl" }, { "lalt", VK_LMENU, "Left Alt" }, { "ralt", VK_RMENU, "Right Alt" },
    { "comma", VK_OEM_COMMA, "Comma" }, { "period", VK_OEM_PERIOD, "Period" }, { "slash", VK_OEM_2, "Slash" }, { "semicolon", VK_OEM_1, "Semicolon" },
    { "insert", VK_INSERT, "Insert" }, { "delete", VK_DELETE, "Delete" }, { "home", VK_HOME, "Home" }, { "end", VK_END, "End" },
    { "pageup", VK_PRIOR, "Page Up" }, { "pagedown", VK_NEXT, "Page Down" }, { "capslock", VK_CAPITAL, "Caps Lock" },
    { "mouse1", VK_LBUTTON, "Left mouse" }, { "mouse2", VK_RBUTTON, "Right mouse" }, { "mouse3", VK_MBUTTON, "Middle mouse" },
    { "mouse4", VK_XBUTTON1, "Mouse 4" }, { "mouse5", VK_XBUTTON2, "Mouse 5" }, { "none", 0, "-" },
};
#define NKEY_NAMES (sizeof key_names / sizeof key_names[0])
/* a key's name for tenchu.ini (label 0) or for the menu (label 1) */
static const char *key_text(int vk, int label, char *t, int n) {
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) snprintf(t, n, "%c", vk);
    else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) snprintf(t, n, label ? "Numpad %d" : "num%d", vk - VK_NUMPAD0);
    else {
        snprintf(t, n, label ? "-" : "none");
        for (unsigned k = 0; k < NKEY_NAMES; k++) if (key_names[k].vk == vk) snprintf(t, n, "%s", label ? key_names[k].label : key_names[k].name);
    }
    return t;
}
/* an arrow key no control is set to: it is still that way on the D-pad, so the game's menus work after a remap */
int cfg_arrow_free(int vk) {
    for (int b = 0; b < CFG_NKEYS; b++) if (g_cfg.keys[b][0] == vk || g_cfg.keys[b][1] == vk) return 0;
    return 1;
}
const char *cfg_key_setting(int b) { return b >= 0 && b < CFG_NKEYS ? key_setting[b] : "key_none"; }
void cfg_key_value(int b, int label, char *out, int n) {
    char x[24], y[24]; int a = g_cfg.keys[b][0], c = g_cfg.keys[b][1];
    if (a && c) snprintf(out, n, label ? "%s / %s" : "%s, %s", key_text(a, label, x, sizeof x), key_text(c, label, y, sizeof y));
    else snprintf(out, n, "%s", key_text(a ? a : c, label, x, sizeof x));
}
/* the first key or mouse button held now that has a name, 0 = none */
int cfg_key_held(void) {
#define HELD(vk) (GetAsyncKeyState(vk) & 0x8000)
    for (int k = '0'; k <= 'Z'; k++) if ((k <= '9' || k >= 'A') && HELD(k)) return k;
    for (int k = VK_NUMPAD0; k <= VK_NUMPAD9; k++) if (HELD(k)) return k;
    for (unsigned k = 0; k < NKEY_NAMES; k++) if (key_names[k].vk && HELD(key_names[k].vk)) return key_names[k].vk;
#undef HELD
    return 0;
}

/* one key name -> virtual-key code; -1 if unknown */
static int parse_key(const char *s) {
    if (s[0] && !s[1] && isalnum((unsigned char)s[0])) return toupper((unsigned char)s[0]);
    if (!_strnicmp(s, "num", 3) && s[3] >= '0' && s[3] <= '9' && !s[4]) return VK_NUMPAD0 + s[3] - '0';
    for (unsigned k = 0; k < NKEY_NAMES; k++)
        if (!_stricmp(s, key_names[k].name)) return key_names[k].vk;
    return -1;
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

static int as_bool(const char *v) { return !_stricmp(v, "1") || !_stricmp(v, "on") || !_stricmp(v, "true") || !_stricmp(v, "yes"); }

/* The settings file's version line. A file without one is version 0; its keys and values mean the same in 1,
   so there is nothing to convert: the first save keeps a copy (wrc.ini.v0.bak) and adds the line. A change
   of meaning adds a step in set() that reads file_version, and raises CFG_VERSION. */
#define CFG_VERSION 2
static int file_version;
/* Version 2: skip_intro is after_first / always / never. Before it, 0 was what every file was written with
   (the default, not a choice), so an older file's 0 means after_first and its 1 means always. */
static int skip_was_zero;
static const char *const skip_name[SKIP_COUNT] = { "after_first", "always", "never" };
const char *config_skip_name(int mode) { return skip_name[mode >= 0 && mode < SKIP_COUNT ? mode : 0]; }

/* a number in v, brought into lo..hi; 0 (and *out untouched) if v is no number */
static int number(const char *v, int lo, int hi, int *out) {
    char *end; long n = strtol(v, &end, 10);
    if (end == v) return 0;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end && *end != ';' && *end != '#') return 0;   /* a comment after the value is allowed */
    *out = n < lo ? lo : n > hi ? hi : (int)n;
    return 1;
}

/* gs_gl.c: which of n monitors the window opens on, for tenchu.ini monitor (want: "" auto, "primary", or part of a
   monitor's own name, case ignored). *how: 0 auto rule, 1 primary asked, 2 name matched, 3 name not connected
   (primary used). -1 = none (n == 0). From Mat Hoffman 2 (3ca5171) and BMX 2 (f69c8b3). */
static int ci_contains(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    if (!nl) return 0;
    for (; *hay; hay++) if (!_strnicmp(hay, needle, nl)) return 1;
    return 0;
}
int monitor_choose(int n, const char *const *names, const int *primary, const int *wide3440, const char *want, int *how) {
    int prim = -1, i;
    for (i = 0; i < n; i++) if (primary[i]) { prim = i; break; }
    if (prim < 0 && n > 0) prim = 0;
    if (want && want[0] && _stricmp(want, "primary")) {
        /* "Name#k" (the menu writes it when monitors share a name): the k-th monitor named exactly so; else the
           first exact name, then the first one containing the text (case ignored) */
        for (i = 0; i < n; i++) if (!_stricmp(names[i], want)) { *how = 2; return i; }   /* a name that itself ends in #k */
        char base[64]; int k = 1;
        snprintf(base, sizeof base, "%s", want);
        char *h = strrchr(base, '#');
        if (h && h[1] >= '1' && h[1] <= '9' && (!h[2] || (h[2] >= '0' && h[2] <= '9' && !h[3]))) {   /* #2 .. #99 */
            int v = atoi(h + 1);
            if (v >= 2) { k = v; *h = 0; }
        }
        int kth = k > 1;
        for (i = 0; i < n; i++) if (!_stricmp(names[i], base) && --k == 0) { *how = 2; return i; }
        if (kth) { *how = 3; return prim; }   /* "Name#2" and that second one is not connected: the primary one */
        for (i = 0; i < n; i++) if (ci_contains(names[i], base)) { *how = 2; return i; }
        *how = 3; return prim;
    }
    if (want && !_stricmp(want, "primary")) { *how = 1; return prim; }
    *how = 0;   /* auto, the old rule: the last 3440x1440 monitor, else a non-primary one, else the primary one */
    for (i = n - 1; i >= 0; i--) if (wide3440[i]) return i;
    for (i = 0; i < n; i++) if (!primary[i]) return i;
    return prim;
}
/* a monitor's name cut to 56 bytes at a UTF-8 character boundary, so "Name#k" fits tenchu.ini's 63 */
void monitor_cut_name(char *s) {
    size_t i = strlen(s);
    if (i <= 56) return;
    i = 56;
    while (i > 0 && ((unsigned char)s[i] & 0xc0) == 0x80) i--;   /* not inside a character */
    s[i] = 0;
}
/* the menu's name for monitor i of n: its own name, or "Name#k" when an earlier one has the same name */
void monitor_key(int n, const char *const *names, int i, char *out, size_t sz) {
    int k = 1;
    for (int j = 0; j < i && j < n; j++) if (!_stricmp(names[j], names[i])) k++;
    if (k == 1) snprintf(out, sz, "%s", names[i]); else snprintf(out, sz, "%s#%d", names[i], k);
}

static void set(const char *k, char *v, int line) {
    if (!_stricmp(k, "version")) return;   /* config_load */
    if (!_stricmp(k, "scale")) { if (!_stricmp(v, "auto")) g_cfg.scale = SCALE_MATCH; else number(v, 1, SCALE_MAX, &g_cfg.scale); }
    else if (!_stricmp(k, "window_size")) {
        int w, h;
        if (_stricmp(v, "auto") && sscanf(v, "%dx%d", &w, &h) == 2) {
            g_cfg.window_w = w < 320 ? 320 : w > 16384 ? 16384 : w; g_cfg.window_h = h < 240 ? 240 : h > 16384 ? 16384 : h;
        }
    }
    else if (!_stricmp(k, "fullscreen")) g_cfg.fullscreen = !strcmp(v, "2") || !_stricmp(v, "borderless") ? FULL_BORDERLESS : as_bool(v) ? FULL_ON : FULL_OFF;
    else if (!_stricmp(k, "monitor")) {   /* auto (or empty) | primary | part of a monitor's name (gs_gl.c) */
        if (!_stricmp(v, "auto")) g_cfg.monitor[0] = 0;
        else snprintf(g_cfg.monitor, sizeof g_cfg.monitor, "%s", v);
    }
    else if (!_stricmp(k, "aspect")) g_cfg.stretch = !_stricmp(v, "stretch");
    else if (!_stricmp(k, "filter")) g_cfg.filter = !_stricmp(v, "nearest") ? FILTER_NEAREST : !_stricmp(v, "bilinear") ? FILTER_BILINEAR
                                  : !_stricmp(v, "sharp") ? FILTER_SHARP : !_stricmp(v, "fsr") ? FILTER_FSR : FILTER_SMOOTH;
    else if (!_stricmp(k, "layers_2d")) g_cfg.scaled_2d = !_stricmp(v, "scaled");
    else if (!_stricmp(k, "motion_blur")) g_cfg.motion_blur = as_bool(v);
    else if (!_stricmp(k, "texture_dump")) g_cfg.texture_dump = as_bool(v);
    else if (!_stricmp(k, "texture_pack")) g_cfg.texture_pack = as_bool(v);
    else if (!_stricmp(k, "texture_memory")) number(v, 64, 16384, &g_cfg.texture_memory);
    else if (!_stricmp(k, "frame_limit")) g_cfg.frame_limit = as_bool(v);
    else if (!_stricmp(k, "vsync")) g_cfg.vsync = as_bool(v);
    else if (!_stricmp(k, "renderer")) g_cfg.vulkan = !_stricmp(v, "vulkan");
    else if (!_stricmp(k, "volume")) { char e[32]; int n;   /* spu2.c reads SPU_VOLUME */
                                       if (number(v, 0, 100, &n) && !getenv("SPU_VOLUME")) { snprintf(e, sizeof e, "SPU_VOLUME=%d", n); _putenv(e); } }
    else if (!_stricmp(k, "gs_thread")) g_gs_thread_cfg = as_bool(v);
    else if (!_stricmp(k, "log_level")) {   /* normal | verbose (main.c turns on the card, pad and frame logs) */
        if (!_stricmp(v, "verbose")) g_cfg.log_verbose = 1;
        else {
            g_cfg.log_verbose = 0;
            if (_stricmp(v, "normal")) LOG("tenchu.ini line %d: log_level \"%s\" read as normal (normal or verbose)\n", line, v);
        }
    }
    else if (!_stricmp(k, "gamepad")) g_cfg.gamepad = as_bool(v);
    else if (!_stricmp(k, "mouse_look")) g_cfg.mouse_look = as_bool(v);
    else if (!_stricmp(k, "mouse_sens")) number(v, 1, 50, &g_cfg.mouse_sens);
    else if (!_stricmp(k, "deadzone")) { if (!_stricmp(v, "default")) g_cfg.deadzone = -1; else number(v, 0, 50, &g_cfg.deadzone); }
    else if (!_stricmp(k, "widescreen")) g_cfg.widescreen = !_stricmp(v, "21:9") ? WS_21_9 : !_stricmp(v, "32:9") ? WS_32_9
                                                  : !_stricmp(v, "16:9") || as_bool(v) ? WS_16_9 : WS_OFF;
    else if (!_stricmp(k, "skip_intro")) {   /* yes and no words stay valid: 1 = always, 0 = never (config_load: older files) */
        int no = !_stricmp(v, "0") || !_stricmp(v, "off") || !_stricmp(v, "false") || !_stricmp(v, "no");
        skip_was_zero = !_stricmp(v, "0");
        g_cfg.skip_intro = no || !_stricmp(v, "never") ? SKIP_NEVER : !_stricmp(v, "always") || as_bool(v) ? SKIP_ALWAYS : SKIP_AFTER_FIRST;
    }
    else if (!_stricmp(k, "intro_seen")) g_cfg.intro_seen = as_bool(v);
    else if (!_stricmp(k, "rumble")) g_cfg.rumble = as_bool(v);
    else if (!_stricmp(k, "god_mode")) g_cfg.god_mode = as_bool(v);
    else if (!_stricmp(k, "pad1")) g_cfg.pad1 = !_stricmp(v, "gamepad2") || !_stricmp(v, "2") ? 1 : 0;
    else if (!_stricmp(k, "pad2")) g_cfg.pad2 = !_stricmp(v, "off") || !_stricmp(v, "0") ? 0 : !_stricmp(v, "gamepad1") ? 2 : 1;
    /* debug switches the runtime reads from the environment (once, lazily) */
    else if (!_stricmp(k, "async_tex_sync")) { if (as_bool(v)) _putenv("GS_ASYNC_TEX_SYNC=1"); }
    else if (!_stricmp(k, "exact_gs_sync")) {}   /* old key: exact is the default now */
    else if (!_stricmp(k, "vu_mode")) {
        if (!_stricmp(v, "interpreter")) _putenv("VU_INTERP=1");
        else if (!_stricmp(v, "check")) _putenv("VU_CHECK=1");
    }
    else if (!_strnicmp(k, "pad_", 4)) {
        for (int b = 0; b < CFG_NKEYS; b++) {
            if (_stricmp(k + 4, key_setting[b] + 4)) continue;
            int s[2] = { PS_NONE, PS_NONE }, n = 0;
            for (char *p = strtok(v, ","); p && n < 2; p = strtok(NULL, ",")) {
                int c = parse_source(trim(p));
                if (c < 0) { LOG("tenchu.ini line %d: unknown gamepad input \"%s\" for %s (use a b x y lb rb lt rt back start ls rs dpad_up ... lstick_up ... rstick_right none)\n", line, trim(p), k); return; }
                s[n++] = c;
            }
            g_cfg.padmap[b][0] = s[0]; g_cfg.padmap[b][1] = s[1];
            return;
        }
        LOG("tenchu.ini line %d: unknown setting %s\n", line, k);
    }
    else {
        for (int b = 0; b < CFG_NKEYS; b++) {
            if (_stricmp(k, key_setting[b])) continue;
            int vk[2] = { 0, 0 }, n = 0;
            for (char *p = strtok(v, ","); p && n < 2; p = strtok(NULL, ",")) {
                int c = parse_key(trim(p));
                if (c < 0) { LOG("tenchu.ini line %d: unknown key \"%s\" for %s\n", line, trim(p), k); return; }
                vk[n++] = c;
            }
            g_cfg.keys[b][0] = vk[0]; g_cfg.keys[b][1] = vk[1];
            return;
        }
        LOG("tenchu.ini line %d: unknown setting %s\n", line, k);
    }
}

static char loaded_path[MAX_PATH];   /* config_save writes back here (made if missing: a fresh install has none) */

/* WRC_SET="key=value;key=value" (tests): settings on top of wrc.ini, never written to it */
static void config_env(void) {
    const char *e = getenv("TENCHU_SET");
    if (!e || !*e) return;
    char buf[4096]; snprintf(buf, sizeof buf, "%s", e);
    for (char *t = buf, *next; t; t = next) {   /* not strtok: set() uses strtok for bindings (Codex) */
        next = strchr(t, ';'); if (next) *next++ = 0;   /* an empty item ("a=1;;b=2") is skipped, not the end */
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = 0; set(trim(t), trim(eq + 1), 0);
    }
    LOG("config: TENCHU_SET %s\n", e);
}
void config_load(const char *path) {
    snprintf(loaded_path, sizeof loaded_path, "%s", path);
    FILE *f = fopen(path, "r");
    if (!f) { LOG("config: no %s yet (defaults; the menu creates it)\n", path); config_env(); return; }
    char buf[512];
    int line = 0;
    while (fgets(buf, sizeof buf, f)) {
        line++;
        char *s = trim(buf);
        if (!*s || *s == '#' || *s == ';') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(s), *v = trim(eq + 1);
        if (!_stricmp(k, "version")) number(v, 0, 1000000, &file_version);
        set(k, v, line);
    }
    fclose(f);
    if (file_version < 2 && skip_was_zero) g_cfg.skip_intro = SKIP_AFTER_FIRST;
    LOG("config: read %s\n", path);
    if (file_version > CFG_VERSION) LOG("config: %s is from a newer version (%d); settings this one knows are used\n", path, file_version);
    config_env();
}

/* The in-game menu (menu.c) changed these settings: write them into wrc.ini.
 * The whole file is read; each `key = value` line of a changed key is replaced
 * in place (comments, order, line endings and the other settings stay), a key
 * the file lacks is added at the end. The new text goes to wrc.ini.new, which
 * then replaces the file; on any error the file is left as it was. If there is
 * no wrc.ini yet (a fresh install), it is made with just the changed keys. */
#define SAVE_MAX 96   /* the menu saves at most 15 settings, 24 pad and 24 key bindings, 2 mouse settings, and 2 added here */
int config_save(const char *const *keys, const char *const *vals, int nkeys) {
    if (nkeys <= 0) return 0;
    if (!loaded_path[0]) { LOG("config: no settings file name, menu changes are not saved\n"); return 0; }
    FILE *f = fopen(loaded_path, "rb");
    long size = 0; char *text = NULL; size_t got = 0; int creating = 0;
    if (!f) {
        DWORD e = GetFileAttributesA(loaded_path) == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
        if (e != ERROR_FILE_NOT_FOUND) { LOG("config: cannot read %s, menu changes are not saved\n", loaded_path); return 0; }
        text = malloc(1); creating = 1;   /* no file yet: start from an empty one */
    } else {
        fseek(f, 0, SEEK_END); size = ftell(f); fseek(f, 0, SEEK_SET);
        text = size >= 0 && size < (16 << 20) ? malloc((size_t)size + 1) : NULL;
        got = text ? fread(text, 1, (size_t)size, f) : 0;
        fclose(f);
    }
    if (!text || got != (size_t)size) { free(text); LOG("config: cannot read %s, menu changes are not saved\n", loaded_path); return 0; }
    text[size] = 0;
    if (memchr(text, 0, (size_t)size)) {    /* UTF-16 or binary: the line walk below would cut it short */
        free(text); LOG("config: %s is not plain text, menu changes are not saved\n", loaded_path); return 0;
    }
    /* an older file: keep a copy before the first write of the new version. The version is read from the file
       as it is now (a launcher may have changed it since the start). */
    int on_disk = 0, old_skip = 0;   /* old_skip: the file says skip_intro = 0 (the last such line counts) */
    for (const char *line = text; line; line = strchr(line, '\n'), line = line ? line + 1 : NULL) {
        const char *p = line; while (*p == ' ' || *p == '\t') p++;
        int ver_line = !_strnicmp(p, "version", 7);
        if (!ver_line && _strnicmp(p, "skip_intro", 10)) continue;
        p += ver_line ? 7 : 10; while (*p == ' ' || *p == '\t') p++;
        if (*p != '=') continue;
        p++; while (*p == ' ' || *p == '\t') p++;
        if (ver_line) on_disk = atoi(p);
        else {   /* the value is exactly 0: nothing but blanks after it */
            const char *q = *p == '0' ? p + 1 : "x"; while (*q == ' ' || *q == '\t' || *q == '\r') q++;
            old_skip = !*q || *q == '\n';
        }
    }
    const char *k2[SAVE_MAX], *v2[SAVE_MAX]; char ver[16]; int migrate = 0;
    if (!creating && on_disk < CFG_VERSION) {   /* a copy left by a failed save is replaced by the current file */
        char bak[MAX_PATH + 16]; snprintf(bak, sizeof bak, "%s.v%d.bak", loaded_path, on_disk);
        migrate = CopyFileA(loaded_path, bak, FALSE);
        if (!migrate) LOG("config: cannot make %s, the file keeps its old version\n", bak);
    }
    if ((creating || migrate) && nkeys < SAVE_MAX - 2) {
        int has_skip = 0;
        for (int i = 0; i < nkeys; i++) { k2[i] = keys[i]; v2[i] = vals[i]; has_skip |= !_stricmp(keys[i], "skip_intro"); }
        /* the version line changes what an old skip_intro = 0 says: write what it meant. Only that: a value the
           launcher wrote since the start, or a WRC_SET override, is not this file's to replace (Codex) */
        if (!has_skip && old_skip) { k2[nkeys] = "skip_intro"; v2[nkeys] = "after_first"; nkeys++; }
        snprintf(ver, sizeof ver, "%d", CFG_VERSION);
        k2[nkeys] = "version"; v2[nkeys] = ver; nkeys++; keys = k2; vals = v2;
    }
    char tmp[MAX_PATH + 8]; snprintf(tmp, sizeof tmp, "%s.new", loaded_path);
    FILE *o = fopen(tmp, "wb");
    if (!o) { free(text); LOG("config: cannot write %s\n", tmp); return 0; }
    int done[SAVE_MAX] = { 0 };
    const char *eol = strstr(text, "\r\n") ? "\r\n" : "\n";
    for (char *line = text; *line; ) {
        char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) + 1 : strlen(line);
        /* the key of this line: text before '=' with blanks trimmed, if not a comment */
        const char *p = line; while (*p == ' ' || *p == '\t') p++;
        int hit = -1;
        if (*p != '#' && *p != ';') {
            const char *eq = memchr(p, '=', len - (size_t)(p - line));
            if (eq) {
                const char *ke = eq; while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
                for (int i = 0; i < nkeys && i < SAVE_MAX; i++)
                    if (strlen(keys[i]) == (size_t)(ke - p) && !_strnicmp(p, keys[i], (size_t)(ke - p))) hit = i;
            }
        }
        if (hit >= 0) { fprintf(o, "%s = %s%s", keys[hit], vals[hit], end ? eol : ""); done[hit] = 1; }
        else fwrite(line, 1, len, o);
        line += len;
    }
    int last_nl = size == 0 || text[size - 1] == '\n';
    for (int i = 0; i < nkeys && i < SAVE_MAX; i++)
        if (!done[i]) { fprintf(o, "%s%s = %s%s", last_nl ? "" : eol, keys[i], vals[i], eol); last_nl = 1; }
    free(text);
    int ok = fflush(o) == 0 && !ferror(o);
    if (ok) ok = FlushFileBuffers((HANDLE)_get_osfhandle(_fileno(o))) != 0;   /* on disk before it replaces the old file */
    ok = fclose(o) == 0 && ok;
    /* a new file never replaces one that appeared since the check (a launcher or editor) */
    if (ok) ok = MoveFileExA(tmp, loaded_path, (creating ? 0 : MOVEFILE_REPLACE_EXISTING) | MOVEFILE_WRITE_THROUGH) != 0;
    if (!ok) DeleteFileA(tmp);
    LOG(ok ? "config: menu settings written to %s\n" : "config: could not write %s, it is unchanged\n", loaded_path);
    return ok;
}
