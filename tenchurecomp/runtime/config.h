/* wrc.ini: the settings the launcher edits. Read once at start-up from the
 * current directory (the game folder). Without the file everything keeps the
 * built-in defaults, so development runs from ../disc behave as before. */
#pragma once

enum { CFG_UP, CFG_DOWN, CFG_LEFT, CFG_RIGHT, CFG_START, CFG_SELECT, CFG_CROSS, CFG_CIRCLE,
       CFG_SQUARE, CFG_TRIANGLE, CFG_L1, CFG_R1, CFG_L2, CFG_R2, CFG_L3, CFG_R3,
       CFG_LS_UP, CFG_LS_DOWN, CFG_LS_LEFT, CFG_LS_RIGHT,
       CFG_RS_UP, CFG_RS_DOWN, CFG_RS_LEFT, CFG_RS_RIGHT, CFG_NKEYS };

/* Xbox (XInput) inputs a PS2 control can be bound to: wrc.ini pad_<control> =
   <input>[,<input>], e.g. pad_cross = a,rt (pad_up ... pad_rstick_right, the
   key_ names with pad_). Analog inputs (triggers, stick directions) on a button
   give its pressure; on a stick direction, the amount. */
enum { PS_NONE, PS_A, PS_B, PS_X, PS_Y, PS_LB, PS_RB, PS_LT, PS_RT, PS_BACK, PS_START, PS_LS, PS_RS,
       PS_DUP, PS_DDOWN, PS_DLEFT, PS_DRIGHT, PS_LSU, PS_LSD, PS_LSL, PS_LSR, PS_RSU, PS_RSD, PS_RSL, PS_RSR, PS_N };
const char *cfg_source_name(int s);     /* ini name: "a", "lt", "lstick_up", "none" */
const char *cfg_source_label(int s);    /* menu text: "Cross", "L2", "Left stick up" */
const char *cfg_control_label(int b);   /* menu text of a PS2 control: "Cross", "Left stick up" */
const char *cfg_action_label(int b);    /* remap page: what the control does, "Jump / Confirm" */
const char *cfg_pad_key(int b);         /* "pad_cross" */
void cfg_pad_defaults(void);
void cfg_pad_value(int b, char *out, int n);   /* the ini value of control b's binding */

/* keyboard and mouse buttons: keys[] holds virtual-key codes, tenchu.ini key_<control> = <key>[, <key>] */
int cfg_arrow_free(int vk);            /* 1: no control uses this arrow key */
const char *cfg_key_setting(int b);     /* "key_cross" */
void cfg_key_defaults(void);            /* mouse look and speed too */
void cfg_key_value(int b, int label, char *out, int n);   /* control b's keys: label 0 for tenchu.ini, 1 for the menu */
int cfg_key_held(void);

#define SCALE_MAX 8
#define SCALE_MATCH (-1)
/* the present filters, in the menu's order */
enum { FILTER_SMOOTH, FILTER_NEAREST, FILTER_BILINEAR, FILTER_SHARP, FILTER_FSR, FILTER_COUNT };

/* widescreen, in the menu's order. The game knows off and on (16:9); the wider two replace its 16:9 at the camera */
enum { WS_OFF, WS_16_9, WS_21_9, WS_32_9, WS_COUNT };

/* fullscreen, in the menu's order. FULL_BORDERLESS is one row taller than the monitor: a driver may take a window
   of exactly the monitor's size for exclusive fullscreen, which stops the game when it switches */
enum { FULL_OFF, FULL_ON, FULL_BORDERLESS, FULL_COUNT };

/* skip_intro, in the menu's order */
enum { SKIP_AFTER_FIRST, SKIP_ALWAYS, SKIP_NEVER, SKIP_COUNT };

typedef struct {
    int scale;             /* internal resolution 1..8, SCALE_MATCH = what the window needs (0 = leave the command line's) */
    int window_w, window_h; /* client size; 0 = default */
    int fullscreen;         /* FULL_*: how the window covers its monitor */
    int skip_intro;         /* SKIP_*: when Start is pressed for the player during the opening movie (pad.c) */
    int intro_seen;         /* the settings file says the intro movie has played once (pad.c writes it) */
    int widescreen;         /* WS_*: wider 3D view (camera hooks in main.c) and a picture of that shape */
    int stretch;            /* 1 = fill the window instead of 4:3 */
    char monitor[64];       /* tenchu.ini monitor: "" = auto (the old rule), "primary", or part of a monitor's name */
    int filter;             /* FILTER_*: how the picture is scaled to the window */
    int scaled_2d;          /* layers_2d = scaled: menus, HUD and movies at the 3D resolution too (default); native: 1x */
    int motion_blur;        /* 1 = the game's own blur in stealth kills (default); 0 = none (gs_gl.c) */
    int texture_dump;       /* write every texture the game draws to textures\dump (texpack.c) */
    int texture_pack;       /* draw the pictures of textures\pack in their place */
    int texture_memory;     /* MB of graphics memory for them */
    int log_verbose;        /* tenchu.ini log_level: 0 normal, 1 verbose (memory card, pads, frame timing; main.c) */
    int frame_limit;        /* 0 = run as fast as possible */
    int vsync;              /* 1 = present in step with a 60/120 Hz display (gs_gl.c choose_vsync) */
    int vulkan;             /* renderer = vulkan: the Vulkan back end draws (gs_vk.c; GS_RENDERER=vulkan does the same) */
    int gamepad;            /* 0 = ignore gamepads */
    int deadzone;           /* stick dead zone in percent, -1 = XInput's own values */
    int rumble;             /* 1 = gamepad vibration when the game asks for it */
    int god_mode;           /* 1 = player 1 loses no health (pad.c pad_god_mode) */
    int mouse_look;         /* 1 = a click in the window captures the mouse; its movement turns the camera itself (pad.c cam_look) */
    int mouse_sens;         /* mouse_look: 0.0004 radians per mouse count per step, 1-50 (4 = 0.09 degrees) */
    int pad1;               /* player 1's gamepad: 0 the first one found, 1 the second (a PC that shows one pad twice, Steam Input...) */
    int pad2;               /* player 2 (port 2): 0 off, 1 the gamepad player 1 does not use, 2 player 1's gamepad (keyboard stays player 1) */
    int keys[CFG_NKEYS][2]; /* virtual-key codes, 0 = none */
    int padmap[CFG_NKEYS][2]; /* PS_ inputs per PS2 control, PS_NONE = none */
} bmx2_cfg;

extern bmx2_cfg g_cfg;
/* monitors (config.c; gs_gl.c lists them at start-up) */
int monitor_choose(int n, const char *const *names, const int *primary, const int *wide3440, const char *want, int *how);
void monitor_cut_name(char *s);
void monitor_key(int n, const char *const *names, int i, char *out, size_t sz);
void config_load(const char *path);
/* write these keys into the settings file (config.c); 1 = written */
int config_save(const char *const *keys, const char *const *vals, int nkeys);
const char *config_skip_name(int mode);   /* the ini word for a SKIP_* */
