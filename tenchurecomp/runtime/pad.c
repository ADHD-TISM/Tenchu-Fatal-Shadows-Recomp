/* Pad: the IOP side of padman (sid 0x80000100/0x80000101), high-level.
 *
 * The game runs its own EE libpad ("xpad" flavour, libpad 2200). padPortOpen
 * hands the IOP a 256-byte area: two 128-byte frames that padman DMAs into
 * every vblank, the EE picking the one with the larger frame counter (+0x58).
 * Layout as read by the game's libpad (fn 1d92a8 getDmaStr, 1d9358 padRead,
 * 1d93d8 padGetState, 1d9578 padInfoAct, 1d9698 padInfoComb, 1d97b8
 * padInfoMode):
 *   +0x00 data[32]   (0 = ok, mode id, buttons active low, sticks, pressure)
 *   +0x30 act info, 4 bytes per actuator; +0x40 comb info, 4 bytes each
 *   +0x50 u16 modeTable[4]   +0x58 frame   +0x60 length
 *   +0x64 modeConfig  +0x65 modeCurId  +0x68 nrOfModes  +0x69 modeCurOffs
 *   +0x6a nrOfActuators  +0x6b numActComb  +0x6e lock
 *   +0x70 state (6 stable, 0 disconnected)  +0x71 reqState (0 done, 2 busy)
 *   +0x72 currentTask (1 = info ready)
 *
 * Port 0 slot 0 (player 1) is a DualShock 2 fed from the keyboard (window
 * focused) and the first XInput controller. Port 1 slot 0 (player 2) is the
 * second XInput controller (wrc.ini pad2 = gamepad2, the default), or the
 * first one (pad2 = gamepad1: then player 1 is the keyboard alone), or off
 * (pad2 = off). Player 2 reads as plugged in only while that controller is
 * connected. Multitap slots 1-3 read as disconnected.
 *
 * PAD_SCRIPT (player 1) and PAD2_SCRIPT (player 2, which then reads as
 * plugged in) = "frame:buttons[,frame:buttons...]" press buttons from a frame
 * on (until the next entry), for headless runs. Buttons are names joined by
 * '+': start select up down left right x square circle triangle l1 r1 l2 r2
 * l3 r3, lup ldown lleft lright rup rdown rleft rright (sticks at full tilt), or '-' for none. Example: PAD_SCRIPT=3700:start,3706:-,3900:x,3906:-
 */
#include "rt.h"
#include "config.h"
#include "iop.h"
#include "sdlpad.h"
#include <windows.h>
#include <stdlib.h>
#include <math.h>

/* button bits of the 16-bit word (data[2] low byte, data[3] high byte), active low */
enum {
    B_SELECT = 1 << 0, B_L3 = 1 << 1, B_R3 = 1 << 2, B_START = 1 << 3,
    B_UP = 1 << 4, B_RIGHT = 1 << 5, B_DOWN = 1 << 6, B_LEFT = 1 << 7,
    B_L2 = 1 << 8, B_R2 = 1 << 9, B_L1 = 1 << 10, B_R1 = 1 << 11,
    B_TRIANGLE = 1 << 12, B_CIRCLE = 1 << 13, B_CROSS = 1 << 14, B_SQUARE = 1 << 15,
};

int g_log_pad;
static u32 area[2][4];          /* EE address per port/slot, 0 = not open */
static u32 frame_no[2][4];
static int pressure_mode[2], analog[2] = { 1, 1 }, mode_lock[2];
/* vibration: padSetActDirect (EE fn 1d99a8) SIF-DMAs a 32-byte block
   {counter, 1, 6, data[6]} into one half (counter & 1) of a 64-byte IOP buffer
   whose address padman returns from open (+20); padSetActAlign (cmd 8) maps
   data bytes to actuators 0 (small motor, on/off) and 1 (large motor, 0-255). */
static u32 act_buf[2];                  /* IOP address per port (slot 0), 0 = none */
static u8 act_align[2][6] = { { 0, 1, 0xff, 0xff, 0xff, 0xff }, { 0, 1, 0xff, 0xff, 0xff, 0xff } };

/* ---- host input ------------------------------------------------------------ */
static DWORD (WINAPI *xi_get)(DWORD, xi_state *);
static DWORD (WINAPI *xi_set)(DWORD, xi_vibration *);
static int xi_tried;
static void xi_load(void);

/* XInputGetState on an empty slot is slow (it looks for the device each call):
   a slot that was empty is tried again only once a second */
static u16 rumble_now[4];               /* last motor values sent per XInput slot: large << 8 | small */
#define RUMBLE_UNKNOWN 0xffff           /* not delivered: the game never makes it (small is 0/1) */
static int xi_present[4];               /* the slot's last reads found a pad */
/* PAD_UNPLUG_TEST=<frame>[,<frame>] (tests, as PAD_SCRIPT; read once): instead of the real pads, slot 0 holds a
   resting pad until the first frame and again from the second, and slots 1-3 are empty. From BMX 2 (0b7657a). */
static int ut_on = -1; static u64 ut_gone, ut_back;
static DWORD pad_get(DWORD idx, xi_state *x) {
    if (ut_on < 0) {
        const char *e = getenv("PAD_UNPLUG_TEST"); char *p = NULL;
        ut_on = e && *e >= '0' && *e <= '9';
        if (ut_on) {
            ut_gone = strtoull(e, &p, 10); ut_back = *p == ',' ? strtoull(p + 1, NULL, 10) : 0;
            LOG("pad: PAD_UNPLUG_TEST: a test pad in slot 0, gone at frame %llu, back at %llu\n",
                (unsigned long long)ut_gone, (unsigned long long)ut_back);
        }
    }
    if (!ut_on) return xi_get(idx, x);
    if (idx != 0 || (g_frame >= ut_gone && (!ut_back || g_frame < ut_back))) return 1167;   /* not connected */
    memset(x, 0, sizeof *x);
    return 0;
}
static u64 retry_at[4]; static int misses[4];
static u64 last_active[4];   /* the frame (+1) the slot's pad last had a button down or a stick or trigger moved */
static int pad_active(const xi_state *x) {
    return x->g.buttons || x->g.lt > 30 || x->g.rt > 30 || abs(x->g.lx) > 7849 || abs(x->g.ly) > 7849 ||
           abs(x->g.rx) > 8689 || abs(x->g.ry) > 8689;
}
/* menu.c, when the menu closes: the game's frames did not advance while it was open, so a slot that went empty
   before it would wait out its retry delay after Resume; read every slot again now (misses kept: an empty slot
   is read once, not 3 times on one frame) */
static int player_slot(int port);
static u16 muted[2];   /* per player: buttons held since the menu closed, kept from the game until released */
void pad_menu_closed(void) {
    muted[0] = muted[1] = 0xffff;
    for (int i = 0; i < 4; i++) {
        retry_at[i] = 0;
        /* a slot the settings no longer read keeps its marks: forget its use, or turning it back on in a later
           pause would pause again for a pad lost meanwhile */
        if (!g_cfg.gamepad || (i != player_slot(0) && i != player_slot(1))) last_active[i] = 0;
    }
}
/* xi_read reads only the players' own slots (read_host), so a slot lost here is a player's pad */
static int xi_read(DWORD idx, xi_state *x) {
    if (!xi_tried) xi_load();
    if (!xi_get || idx > 3 || g_frame < retry_at[idx]) return 0;
    if (pad_get(idx, x) == 0) {
        if (!xi_present[idx]) { LOG("pad: controller found in XInput slot %lu at frame %llu\n", (unsigned long)idx, (unsigned long long)g_frame); last_active[idx] = 0; }   /* maybe another pad: not used yet */
        misses[idx] = 0; xi_present[idx] = 1;
        if (pad_active(x) || ut_on > 0) last_active[idx] = g_frame + 1;   /* the test pad counts as in use */
        return 1;
    }
    /* a connected pad that misses one read (a wireless blip) is retried next frame;
       only after 3 misses in a row is the slot treated as empty */
    if (++misses[idx] >= 3) {
        retry_at[idx] = g_frame + 60; rumble_now[idx] = RUMBLE_UNKNOWN;   /* resend vibration on replug */
        if (xi_present[idx]) {
            LOG("pad: controller in XInput slot %lu lost at frame %llu\n", (unsigned long)idx, (unsigned long long)g_frame);
            /* a pad used in the last minute: pause in the menu, as consoles do. An idle pad that switches
               itself off (an unused second pad) does not pause the game. */
            if (last_active[idx] && g_frame + 1 - last_active[idx] < 3600) {
                LOG("pad: the gamepad in slot %lu was disconnected: the game pauses\n", (unsigned long)idx);
                void menu_request_open(void); menu_request_open();
            }
        }
        xi_present[idx] = 0;
    }
    return 0;
}

static void xi_load(void) {
    xi_tried = 1;
    /* SDL3.dll next to the exe first (every kind of pad), else XInput (Xbox-style pads only). Known issue:
       on 2026-12-12 (AMD) many OpenGL runs with SDL open were at half speed; not reproduced an hour later,
       cause unknown (docs/modern-port-status.md). The owner keeps SDL on for both renderers. */
    char why[128];
    if (plat_sdlpad_open(why, sizeof why)) {
        xi_get = (DWORD (WINAPI *)(DWORD, xi_state *))plat_xinput_get;   /* one convention on x86-64 */
        xi_set = (DWORD (WINAPI *)(DWORD, xi_vibration *))plat_xinput_set;
        LOG("pad: gamepads read through %s\n", why);
        return;
    }
    LOG("pad: SDL not used (%s): Xbox-style (XInput) pads only\n", why);
    const char *dlls[] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
    for (int i = 0; i < 3 && !xi_get; i++) {
        HMODULE m = LoadLibraryA(dlls[i]);
        if (m) {
            xi_get = (DWORD (WINAPI *)(DWORD, xi_state *))(void *)GetProcAddress(m, "XInputGetState");
            xi_set = (DWORD (WINAPI *)(DWORD, xi_vibration *))(void *)GetProcAddress(m, "XInputSetState");
        }
    }
}

/* the XInput slot that is this player's pad, or -1 */
static int player_slot(int port) {
    if (!g_cfg.gamepad) return -1;
    int p1 = g_cfg.pad1 ? 1 : 0;   /* tenchu.ini pad1: which gamepad player 1 takes */
    if (port == 0) return g_cfg.pad2 == 2 ? -1 : p1;
    return g_cfg.pad2 == 0 ? -1 : g_cfg.pad2 == 2 ? p1 : 1 - p1;
}

static u64 rumble_retry[4];             /* a send failed (no pad): next try at this frame */
static void rumble_send(int idx, u16 v) {
    if (idx < 0 || idx > 3 || rumble_now[idx] == v || g_frame < rumble_retry[idx]) return;
    if (xi_set && !xi_present[idx]) return;   /* no pad there: sent when one is read again */
    if (g_log_pad) LOG("pad: rumble slot %d large %u small %u at frame %llu\n", idx, v >> 8, (v & 0xff) != 0, (unsigned long long)g_frame);
    if (!xi_set || ut_on > 0) { rumble_now[idx] = v; return; }   /* PAD_UNPLUG_TEST: the test pad has no motors */
    xi_vibration vib = { (WORD)((v >> 8) * 257), (WORD)((v & 0xff) ? 0xffff : 0) };
    /* only a delivered value is remembered; a failed one (no pad, a wireless
       blip) leaves the slot unknown, so the next value, a stop included, is
       retried once a second until it gets through */
    if (xi_set((DWORD)idx, &vib) == 0) rumble_now[idx] = v;
    else { rumble_now[idx] = RUMBLE_UNKNOWN; rumble_retry[idx] = g_frame + 60; }
}
static void rumble_stop_all(void) {
    for (int i = 0; i < 4; i++) if (rumble_now[i]) { rumble_retry[i] = 0; rumble_send(i, 0); }
}

/* menu.c: the raw XInput buttons of the first two pads, and a stop for the motors while the game is paused. The menu
   always reads both, also a pad no player uses (gamepad = 0, pad2 = off, the other one chosen as player 1): whatever
   the pad settings say, a connected pad can open the menu and change them back */
static int slot_owned(int s) { return s == player_slot(0) || s == player_slot(1); }
/* the pads whose input counts as a player's: the players' slots, or slot 0 with gamepad = 0 */
static int slot_plays(int s) { return g_cfg.gamepad ? slot_owned(s) : s == 0; }
/* per pad: b[0], b[1] the buttons of the menu's two pads (a chord such as
   Start+Back is only one pad's, never two pads' merged: Codex) */
int pad_menu_buttons2(int b2[2]) {
    b2[0] = b2[1] = 0;
    if (!xi_tried) xi_load();
    if (!xi_get) return 0;
    extern volatile int g_menu_open;
    /* a player's slot: only when pad_vsync found a pad in it (it keeps the miss count); while the
       game is paused g_frame stands still, and no one else reads a slot without a player, so there
       an empty slot is tried once a second by the clock instead */
    static DWORD menu_retry_at[4]; static unsigned char waiting[4]; DWORD t = GetTickCount();
    for (int s = 0; s < 2; s++) {
        /* paused: a slot whose read failed waits a second (the difference is only taken
           while waiting, 1 s from the failure, so the 49.7-day tick wrap cannot block it) */
        if (g_menu_open || !slot_owned(s) ? waiting[s] && (int)(t - menu_retry_at[s]) < 0 : !xi_present[s]) continue;
        xi_state x;
        if (pad_get((DWORD)s, &x) == 0) { b2[s] = x.g.buttons; waiting[s] = 0; }
        else { waiting[s] = 1; menu_retry_at[s] = t + 1000; }
    }
    return b2[0] | b2[1];
}
int pad_menu_buttons(void) { int b2[2]; return pad_menu_buttons2(b2); }
void pad_rumble_stop(void) { rumble_stop_all(); }

/* newest motor values the game DMA'd for a port: large << 8 | small (0 = off) */
static u16 rumble_read(int port) {
    u32 a = act_buf[port];
    if (!a) return 0;
    u32 c0 = ir32(a), c1 = ir32(a + 32);
    if (g_log_pad) {
        static u32 seen[2];
        static int nlog;   /* the game may write its motor block every frame: the first 50 changes only */
        if (c0 + c1 != seen[port]) {
            seen[port] = c0 + c1;
            if (nlog < 50 && ++nlog) LOG("pad: act block for player %d: counters %u %u%s\n", port + 1, c0, c1, nlog == 50 ? " (no more of these lines)" : "");
        }
    }
    u32 half = (s32)(c1 - c0) > 0 ? a + 32 : a;   /* the larger counter is the newer block */
    u8 d[6]; for (int k = 0; k < 6; k++) d[k] = ir8(half + 12 + k);
    u8 small = act_align[port][0] < 6 ? d[act_align[port][0]] : 0;
    u8 large = act_align[port][1] < 6 ? d[act_align[port][1]] : 0;
    return (u16)(large << 8 | (small ? 1 : 0));
}

typedef struct { u16 buttons; u8 lx, ly, rx, ry; u8 press[16]; } pad_in;   /* press: pressure per button bit, 0 = full if pressed */
/* the button bit of each PS2 control (config.h CFG_ order) */
static const u16 ctl_bit[16] = { B_UP, B_DOWN, B_LEFT, B_RIGHT, B_START, B_SELECT, B_CROSS, B_CIRCLE,
                                 B_SQUARE, B_TRIANGLE, B_L1, B_R1, B_L2, B_R2, B_L3, B_R3 };

static const struct { const char *name; u16 bit; } bnames[] = {
    { "select", B_SELECT }, { "l3", B_L3 }, { "r3", B_R3 }, { "start", B_START },
    { "up", B_UP }, { "right", B_RIGHT }, { "down", B_DOWN }, { "left", B_LEFT },
    { "l2", B_L2 }, { "r2", B_R2 }, { "l1", B_L1 }, { "r1", B_R1 },
    { "triangle", B_TRIANGLE }, { "circle", B_CIRCLE }, { "x", B_CROSS }, { "cross", B_CROSS },
    { "square", B_SQUARE },
};

typedef struct { u64 frame; u16 buttons; u8 sticks; } script_ev;   /* sticks: bits lup ldown lleft lright rup rdown rleft rright */
static script_ev scripts[2][4096];
static int nscripts[2] = { -1, -1 };

static void script_load(int port) {
    script_ev *script = scripts[port];
    int nscript = 0;
    const char *s = getenv(port ? "PAD2_SCRIPT" : "PAD_SCRIPT");
    while (s && *s && nscript < 4096) {
        char *e; u64 f = strtoull(s, &e, 10);
        if (*e != ':') break;
        s = e + 1;
        u16 b = 0; u8 st = 0;
        static const char *const snames[8] = { "lup", "ldown", "lleft", "lright", "rup", "rdown", "rleft", "rright" };
        while (*s && *s != ',') {
            const char *t = s; while (*s && *s != '+' && *s != ',') s++;
            size_t n = (size_t)(s - t);
            for (unsigned k = 0; k < sizeof bnames / sizeof bnames[0]; k++)
                if (strlen(bnames[k].name) == n && !_strnicmp(t, bnames[k].name, n)) b |= bnames[k].bit;
            for (int k = 0; k < 8; k++) if (strlen(snames[k]) == n && !_strnicmp(t, snames[k], n)) st |= 1u << k;   /* full tilt */
            if (*s == '+') s++;
        }
        script[nscript].frame = f; script[nscript].buttons = b; script[nscript].sticks = st; nscript++;
        if (*s == ',') s++;
    }
    nscripts[port] = nscript;
    if (nscript) LOG("pad: %d scripted inputs for player %d\n", nscript, port + 1);
}

static u8 stick(int neg, int pos) { return neg && !pos ? 0x00 : pos && !neg ? 0xff : 0x80; }

static void gamepad_in(pad_in *p, const xi_state *x);

/* skip_intro: Tenchu's opening movie (\BIN\OPE.BIN, after the SEGA, K2 and
   FromSoftware logo movies, which are not skipped) ends on Start. While its
   sectors are being streamed (cdvd.c intro_mark sets g_intro_read_frame) and
   it has played 20 frames, player 1's Start is held 6 frames, once; if the
   movie still plays 90 frames later, once more (3 tries). Start is never
   pressed outside the movie, so the title screen behind it is not passed.
   Returns the buttons to add. */
volatile u64 g_intro_read_frame, g_intro_reads;
/* The movie has played once: intro_seen = 1 in tenchu.ini, for skip_intro = after_first. A test run
   (PAD_SCRIPT) records nothing: it must not change the player's settings file. WRC_SET alone does not stop
   it: RecompLauncher sets it in Big Picture (fullscreen=1). This run's
   g_cfg.intro_seen stays as loaded, so the first launch plays every showing of the movie. */
static void intro_record(void) {
    static int recorded;
    if (recorded || g_cfg.intro_seen || getenv("PAD_SCRIPT")) return;
    recorded = 1;
    const char *k = "intro_seen", *v = "1";
    config_save(&k, &v, 1);
}
static int intro_press(void) {
    static u64 seen, reads0, pressed; static int tries, done, playing;
    if (pressed && g_frame - pressed < 6) return B_START;   /* a press is held its 6 frames, the last one too (Codex) */
    u64 last = g_intro_read_frame;
    if (!last || g_frame - last > 30) {   /* not playing */
        if (pressed && !done) { done = 1; LOG("pad: skip_intro done (the intro stopped)\n"); }   /* never again this run, e.g. an attract replay (Codex) */
        /* a movie this run skipped has not been seen (skip_intro = always, then after_first: Codex) */
        if (playing) { playing = 0; if (!pressed) intro_record(); }
        seen = 0; return 0;
    }
    if (!seen) { seen = g_frame; reads0 = g_intro_reads; }
    /* playing = still being streamed for 20 frames and 5 reads: a stray read is not a showing */
    if (g_frame - seen < 20 || g_intro_reads - reads0 < 5) return 0;
    playing = 1;
    int skip = g_cfg.skip_intro == SKIP_ALWAYS || (g_cfg.skip_intro == SKIP_AFTER_FIRST && g_cfg.intro_seen);
    if (!skip || done || tries >= 3) return 0;
    if (!pressed || g_frame - pressed > 90) {
        pressed = g_frame; tries++;
        if (g_log_pad || tries == 1) LOG("pad: skip_intro presses Start at frame %llu\n", (unsigned long long)g_frame);
    }
    return g_frame - pressed < 6 ? B_START : 0;
}

/* AUTOPILOT=1 (test runs with PAD_SCRIPT only; NOTES "Autopilot"): reads Rin and the enemies from EE RAM
   so a scripted run can play a level. Data (Hagakure Village, 2026-12-15):
   - characters are heap blocks of 0x1800 bytes (block header: +0 prev, +4 next, +8 size 0x1800, +0xc 0x17a0);
     +0x20 the update function: 0x00181650 Rin, 0x0019eae0 a guard;
   - +0x64 heading (radians; facing (-sin, -cos) in x z), +0x70 position x y z (y down, ~1 unit = 1 cm),
     +0xa0 health (float; Rin 100, guards 30-35). */
static int autopilot_on = -1;
#define AP_RAM ((u64)sizeof ee_ram)
#define AP_RIN_T 0x00181650u
#define AP_FOE_T 0x0019eae0u
static u32 ap_rd(u32 a) { u64 pa = a & 0x1fffffffu; return pa + 4 <= AP_RAM ? *(u32 *)(ee_ram + pa) : 0; }
static float ap_f(u32 a) { u32 w = ap_rd(a); float f; memcpy(&f, &w, 4); return f; }
static int ap_isobj(u32 a, u32 t) { return ap_rd(a + 8) == 0x1800 && ap_rd(a + 12) == 0x17a0 && ap_rd(a + 0x20) == t; }
static u32 ap_rin, ap_foe[32]; static int ap_nfoe;
static void ap_scan(void) {
    ap_rin = 0; ap_nfoe = 0;
    for (u32 a = 0x100000; a + 0x1800 <= AP_RAM; a += 0x80) {
        if (ap_rd(a + 8) != 0x1800 || ap_rd(a + 12) != 0x17a0) continue;
        u32 t = ap_rd(a + 0x20);
        if (t == AP_RIN_T && !ap_rin) ap_rin = a;
        else if (t == AP_FOE_T && ap_nfoe < 32) ap_foe[ap_nfoe++] = a;
    }
}
/* camera (static): +0x00 eye, +0x20 forward, +0x40 look-at. Left stick up runs along the camera's yaw,
   right turns to its right: stick angle = wanted heading - camera yaw (lx = sin, ly = -cos). */
#define AP_CAM 0x004fcb90u
static float ap_yaw_of(float dx, float dz) { return atan2f(-dx, -dz); }
static float ap_wrap(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; }

/* the camera object (fn 0x001f02f0, its first word): +0x40 look-at, +0x50 eye, +0xa8 yaw (radians, the right
   stick adds its turn here; with the stick centred the game eases it 3.6% a frame towards Rin's heading),
   +0xc5 the stick's hold counter (its turn speeds up). Pitch has no field: the game turns the eye vector itself
   around the look-at. CAM_PTR is the game's own pointer to it: set when a level makes the camera, cleared when the
   camera ends (0x001f2ef0). The camera ends without a player, and stands still while CAM_OFF is set (fn 0x001f02f0). */
#define CAM_FN 0x001f02f0u
#define CAM_PTR 0x00477d18u      /* gp - 0x5b58 (gp = 0x47d870) */
#define CAM_PLAYER 0x00477c58u   /* gp - 0x5c18 */
#define CAM_OFF 0x00477d5cu      /* gp - 0x5b14 */
#define TUTOR_MENU 0x00477e0cu   /* gp - 0x5a64: the tutorial menu while it is open (fn 0x002a7c60 to 0x002a7d00); the lesson's camera runs behind it */
static u32 cam_find(void) {
    u32 o = ap_rd(CAM_PTR);
    return o >= 0x100000 && o + 0x100 <= AP_RAM && ap_rd(o) == CAM_FN && ap_rd(CAM_PLAYER) && !ap_rd(CAM_OFF) &&
           !ap_rd(TUTOR_MENU) ? o : 0;
}
extern u32 g_cam_runs;
/* turns the camera by yaw (radians, + = the right stick's right); 0 without a camera */
static int cam_turn(float yaw) {
    u32 o = cam_find();
    if (!o) return 0;
    float y = ap_f(o + 0xa8);
    if (!(fabsf(y) < 100.f)) return 0;
    y = remainderf(y + yaw, 6.2831853f);
    memcpy(ee_ram + o + 0xa8, &y, 4);
    /* the eye too, around the look-at's vertical axis: the game only eases the view towards a new yaw */
    float ex = ap_f(o + 0x50) - ap_f(o + 0x40), ez = ap_f(o + 0x58) - ap_f(o + 0x48);
    if (fabsf(ex) < 1e5f && fabsf(ez) < 1e5f) {
        float c = cosf(yaw), s = -sinf(yaw), nx = ap_f(o + 0x40) + ex * c - ez * s, nz = ap_f(o + 0x48) + ex * s + ez * c;
        memcpy(ee_ram + o + 0x50, &nx, 4); memcpy(ee_ram + o + 0x58, &nz, 4);
    }
    return 1;
}
/* the eye's elevation above the look-at (radians, + = higher, looking down); set != NULL moves the eye there,
   kept within +-1.2. Returns 0 without a camera. The game eases the elevation back to its own each frame. */
static int cam_elev(float *get, const float *set) {
    u32 o = cam_find();
    if (!o) return 0;
    float e[3], l[3];
    for (int k = 0; k < 3; k++) { e[k] = ap_f(o + 0x50 + 4 * k); l[k] = ap_f(o + 0x40 + 4 * k); }
    float dx = e[0] - l[0], dy = e[1] - l[1], dz = e[2] - l[2], h = sqrtf(dx * dx + dz * dz), r = sqrtf(h * h + dy * dy);
    if (!(r > 1.f && r < 1e5f && h > 1e-3f)) return 0;
    if (get) *get = atan2f(-dy, h);   /* y is down */
    if (set) {
        float el = *set > 1.2f ? 1.2f : *set < -1.2f ? -1.2f : *set;
        float k = r * cosf(el) / h, v[3] = { l[0] + dx * k, l[1] - r * sinf(el), l[2] + dz * k };
        for (int j = 0; j < 3; j++) memcpy(ee_ram + o + 0x50 + 4 * j, &v[j], 4);
    }
    return 1;
}

/* mouse look, native: yaw (radians, + = right) goes into the camera's own yaw; pitch (+ = look up) moves the
   eye, and from the first vertical move the elevation is held there every frame (the game would ease it back)
   until cam_release: the mouse let go, the right stick moved vertically, or the camera ended, changed, jumped or
   stood still (a restart, a pause, a cut scene). */
static float sneak_yaw; static int sneak_on, sneak_late;   /* sneak_stick */
static int cam_hold, cam_still, cam_test; static float cam_hold_el, cam_yaw, cam_pitch; static u32 cam_hold_obj;   /* cam_test: CAM_TEST holds like a mouse */
static void cam_release(void) {
    if (cam_test && cam_hold) LOG("cam: hold ended at frame %llu\n", (unsigned long long)g_frame);
    cam_hold = 0; cam_still = 0; sneak_late = 0; cam_yaw = cam_pitch = sneak_yaw = 0.f;
}
/* sneaking (camera action 3) she keeps her heading, the camera is pulled behind her by 20% a frame and the right stick
   turns her, not the camera: a yaw written to the camera is gone at once. There the mouse pushes the right stick, and
   the game's turn function (0x0017ded0, 1.5 degrees a frame) gets the mouse's angle instead, so all the game's own
   rules for turning stay. sneak_on: polls the pushed stick may still be on its way to the game after the last movement. */
#define PL_RX 5456   /* player: the right stick's x step, 0..8, as the turn code reads it */
static int cam_sneaks(void) {
    u32 p = ap_rd(CAM_PLAYER);
    return cam_find() && p < AP_RAM - 0x100 && (ap_rd(p + 0x70) & 0x1fff) == 3;
}
/* once a poll: the stick push. An angle the game does not take within 8 polls (an attack, a roll) is dropped */
static void sneak_stick(pad_in *p) {
    if (!sneak_on) return;
    /* not sneaking, the player's own right stick, or the time is up: nothing may wait for a later movement */
    if (!cam_sneaks() || p->rx != 0x80 || !--sneak_on) { sneak_on = sneak_late = 0; sneak_yaw = 0.f; return; }
    if (sneak_yaw == 0.f) return;
    if (++sneak_late > 8) { sneak_late = 0; sneak_yaw = 0.f; return; }
    p->rx = sneak_yaw > 0.f ? 0xff : 0;
}
/* main.c ee_hook, at the start of the game's turn function (a0 the character, f12 the angle) */
void pad_sneak_turn(void) {
    u32 s = GW(4); s8 rx;
    if (!sneak_on || !cam_sneaks() || s != ap_rd(ap_rd(CAM_PLAYER) + 0x64) || s >= AP_RAM - 0x2000) return;
    rx = (s8)ee_ram[s + PL_RX];
    if (rx > 0 && rx < 7) return;   /* a turn by the left stick */
    ee.fpr[12].f = sneak_yaw; cam_turn(sneak_yaw);   /* the camera with her, not 20% a frame behind */
    sneak_yaw = 0.f; sneak_late = 0;
}
/* God mode (menu, god_mode). Character object s (GW(4)): +0x1556 0 = player 1, +0x80 health, +0x84 full health,
   +0x16f8 bit 1 = the game's own "this hit takes no health" (0x001e7550 tests and clears it, the hit still shows).
   hit: 0x001e7550 starts. Else once a frame: health back to full, for the losses that do not go through there (state
   0x0018cf60 takes 32 to 42 of 100, at least 20 frames apart). Dead stays dead, and a pit or deep water still kills: she would fall for ever. */
void pad_god_mode(int hit) {
    u32 s = GW(4) & 0x1fffffffu;
    if (s < 0x100000 || s >= AP_RAM - 0x2000 || *(s16 *)(ee_ram + s + 0x1556)) return;
    float *hp = (float *)(ee_ram + s + 0x80), full = hp[1];
    if (!(hp[0] >= 1.f)) return;
    if (hit) { *(u32 *)(ee_ram + s + 0x16f8) |= 2; return; }
    if (!(full > hp[0] && full <= 10000.f)) return;
    hp[0] = hp[2] = full;
    *(float *)(ee_ram + 0x672130) = *(float *)(ee_ram + 0x672138) = full;   /* the health bar: before and now */
}
static void cam_look(float yaw, float pitch) {
    u32 o = cam_find();
    if (!o || o != cam_hold_obj) { cam_release(); cam_hold_obj = o; if (!o) return; }
    if (yaw != 0.f && cam_sneaks()) { sneak_yaw += yaw; sneak_on = 9; yaw = 0.f; }
    cam_yaw += yaw; cam_pitch += pitch;
    static u32 runs;
    if (g_cam_runs == runs) {   /* one write per camera run; movement waits for the next run, but not through a pause */
        if (++cam_still > 8) { cam_release(); cam_still = 9; }
        return;
    }
    /* the view jumped (a lesson or level starts over with the same camera): the game's own view again */
    static float at[3]; float d = 0.f;
    for (int k = 0; k < 3; k++) { float v = ap_f(o + 0x40 + 4 * k); d += fabsf(v - at[k]); at[k] = v; }
    if (d > 300.f) { cam_release(); return; }
    runs = g_cam_runs; cam_still = 0; yaw = cam_yaw; pitch = cam_pitch; cam_yaw = cam_pitch = 0.f;
    if (yaw != 0.f) cam_turn(yaw);
    float el;
    if (!cam_elev(&el, NULL)) { cam_hold = 0; return; }
    if (!cam_hold && pitch == 0.f) return;
    if (!cam_hold) { cam_hold = 1; cam_hold_el = el; }
    cam_hold_el -= pitch;
    /* not below the stick's lowest view (3 degrees, in the open): lower, the eye meets the floor and the game pulls it
       in until Rin fills the picture (hand test 2026-12-18) */
    if (cam_hold_el > 1.2f) cam_hold_el = 1.2f; if (cam_hold_el < 0.05f) cam_hold_el = 0.05f;
    cam_elev(NULL, &cam_hold_el);
}

/* the map: a grid of 50-unit cells (narrow gaps count) from Rin's start eastwards (the village lies east and south). Nothing is known at first; a step from a cell to a
   neighbour that fails (Rin does not get there) blocks that step, and A* plans around the blocked steps. */
#define AP_G 256
#define AP_CELL 50.f
static u8 ap_block[AP_G][AP_G];          /* bit d: the step in direction d failed twice */
static u8 ap_tried[AP_G][AP_G];          /* bit d: it failed once (the retry jumps) */
static float ap_ox, ap_oz;
static const int ap_dx[8] = { 1, 1, 0, -1, -1, -1, 0, 1 }, ap_dz[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
static int ap_cx(float x) { int c = (int)floorf((x - ap_ox) / AP_CELL); return c < 0 ? 0 : c >= AP_G ? AP_G - 1 : c; }
static int ap_cz(float z) { int c = (int)floorf((z - ap_oz) / AP_CELL); return c < 0 ? 0 : c >= AP_G ? AP_G - 1 : c; }
static float ap_wx(int c) { return ap_ox + (c + 0.5f) * AP_CELL; }
static float ap_wz(int c) { return ap_oz + (c + 0.5f) * AP_CELL; }
static int ap_path[AP_G * AP_G], ap_plen;   /* cells (x | z << 8) from the next one to the goal */
/* A* from (x0,z0) to (x1,z1); returns the path length in cells, 0 when there is no path */
static int ap_plan(int x0, int z0, int x1, int z1) {
    static float g[AP_G * AP_G]; static int from[AP_G * AP_G]; static u8 closed[AP_G * AP_G];
    static int heap[AP_G * AP_G * 8]; static float hk[AP_G * AP_G * 8]; int hn = 0;
    for (int i = 0; i < AP_G * AP_G; i++) { g[i] = 1e30f; closed[i] = 0; }
    int s = x0 | z0 << 8, t = x1 | z1 << 8;
#define H(c) sqrtf((float)((((c) & 255) - x1) * (((c) & 255) - x1) + (((c) >> 8) - z1) * (((c) >> 8) - z1)))
#define PUSH(c, k) do { int i_ = hn++; while (i_ && hk[(i_ - 1) / 2] > (k)) { heap[i_] = heap[(i_ - 1) / 2]; hk[i_] = hk[(i_ - 1) / 2]; i_ = (i_ - 1) / 2; } heap[i_] = (c); hk[i_] = (k); } while (0)
    g[s] = 0; from[s] = -1; PUSH(s, H(s));
    int found = 0;
    while (hn) {
        int c = heap[0]; float lk = hk[--hn]; int lc = heap[hn], i = 0;
        if (hn) {
            for (;;) { int l = 2 * i + 1; if (l >= hn) break; if (l + 1 < hn && hk[l + 1] < hk[l]) l++; if (hk[l] >= lk) break; heap[i] = heap[l]; hk[i] = hk[l]; i = l; }
            heap[i] = lc; hk[i] = lk;
        }
        if (closed[c]) continue;
        closed[c] = 1;
        if (c == t) { found = 1; break; }
        int cx = c & 255, cz = c >> 8;
        for (int d = 0; d < 8; d++) {
            if (ap_block[cx][cz] & (1 << d)) continue;
            int nx = cx + ap_dx[d], nz = cz + ap_dz[d];
            if (nx < 0 || nz < 0 || nx >= AP_G || nz >= AP_G) continue;
            if ((d & 1) && (ap_block[cx][cz] & (1 << ((d + 1) & 7) | 1 << ((d + 7) & 7)))) continue;   /* no corner cutting */
            int n = nx | nz << 8; float ng = g[c] + ((d & 1) ? 1.4142f : 1.f);
            if (ng < g[n] && hn < AP_G * AP_G * 8) { g[n] = ng; from[n] = c; PUSH(n, ng + H(n)); }
        }
    }
#undef H
#undef PUSH
    if (!found) return ap_plen = 0;
    int n = 0; for (int c = t; c != s; c = from[c]) n++;
    ap_plen = n; for (int c = t, k = n - 1; c != s; c = from[c], k--) ap_path[k] = c;
    return n;
}

/* per-guard state, kept by the guard's block address (the scan order changes when blocks come and go) */
static u32 ap_gaddr[64]; static float ap_ghp[64]; static u64 ap_gskip[64]; static int ap_ng;
static int ap_gslot(u32 e) {
    for (int i = 0; i < ap_ng; i++) if (ap_gaddr[i] == e) return i;
    int i = ap_ng < 64 ? ap_ng++ : -1;
    for (int k = 0; i < 0 && k < 64; k++) {   /* full: reuse the slot of a block no longer in the scan */
        int live = 0; for (int j = 0; j < ap_nfoe; j++) live |= ap_foe[j] == ap_gaddr[k];
        if (!live) i = k;
    }
    if (i < 0) i = 0;
    ap_gaddr[i] = e; ap_ghp[i] = 0; ap_gskip[i] = 0;
    return i;
}
static int ap_ok(float v) { return v > -1e6f && v < 1e6f; }

static void autopilot(pad_in *p) {
    static u64 last_scan, done_frame = ~0ull, last_frame, step_at, back_until, start, target_since, wd_at;
    static pad_in out; static int kills, step_d = -1, step_cx, step_cz, replan = 1, nblock, step_jump;
    static u32 tgt; static float step_x, step_z, wd_x, wd_z, back_yaw; static u64 jump_at;
    if (done_frame == g_frame) { *p = out; return; }
    done_frame = g_frame;
    for (int i = 0; i < nscripts[0]; i++) if (scripts[0][i].frame >= g_frame) { out = *p; return; }   /* the script still runs */
    /* rescan every 120 frames; while Rin is missing (loading, cutscenes) every 30 */
    if ((ap_rin && !ap_isobj(ap_rin, AP_RIN_T)) || g_frame - last_scan >= (ap_rin ? 120u : 30u)) { ap_scan(); last_scan = g_frame; }
    out = *p;
    if (!ap_rin) return;
    u32 r = ap_rin;
    float x = ap_f(r + 0x70), y = ap_f(r + 0x74), z = ap_f(r + 0x78), hp = ap_f(r + 0xa0);
    const float cf[3] = { ap_f(AP_CAM + 0x20), ap_f(AP_CAM + 0x24), ap_f(AP_CAM + 0x28) };
    if (!(cf[0] * cf[0] + cf[2] * cf[2] > 0.01f) || !ap_ok(x) || !ap_ok(y) || !ap_ok(z)) return;
    if (!start) {
        start = g_frame; ap_ox = x - 3200.f; ap_oz = z - 9600.f;   /* x -3200..+9600, z -9600..+3200 */
        LOG("autopilot: Rin at %.0f %.0f %.0f, %d guards, driving from frame %llu\n", x, y, z, ap_nfoe, (unsigned long long)g_frame);
    }
    float cam = ap_yaw_of(cf[0], cf[2]);
    int cx = ap_cx(x), cz = ap_cz(z);
    /* the nearest guard alive and not skipped; the current one is kept unless another is 15% nearer */
    u32 best = 0; float bd = 1e30f, td = 1e30f;
    for (int i = 0; i < ap_nfoe; i++) {
        u32 e = ap_foe[i]; int s = ap_gslot(e); float ehp = ap_f(e + 0xa0), ex = ap_f(e + 0x70), ez = ap_f(e + 0x78);
        if (!(ehp > 0) && ap_ghp[s] > 0) { kills++; LOG("autopilot: guard %08x down at frame %llu (%d down)\n", e, (unsigned long long)g_frame, kills); }
        ap_ghp[s] = ehp;
        if (!(ehp > 0) || !ap_ok(ex) || !ap_ok(ez) || g_frame < ap_gskip[s]) continue;
        float d = (ex - x) * (ex - x) + (ez - z) * (ez - z);
        if (e == tgt) td = d;
        if (d < bd) { bd = d; best = e; }
    }
    if (td < 1e30f && bd > td * 0.7225f) { best = tgt; bd = td; }   /* 0.85 squared */
    if (best != tgt) {
        tgt = best; replan = 1; target_since = g_frame;
        if (best) LOG("autopilot: frame %llu target guard %08x at %.0f %.0f %.0f, %.0f away\n", (unsigned long long)g_frame, best,
                      ap_f(best + 0x70), ap_f(best + 0x74), ap_f(best + 0x78), sqrtf(bd));
        else LOG("autopilot: frame %llu no guard left to go to (%d down)\n", (unsigned long long)g_frame, kills);
    }
    if (!tgt) { out.lx = out.ly = 0x80; out.buttons = 0; *p = out; return; }
    u32 e = tgt;
    float tx = ap_f(e + 0x70), ty = ap_f(e + 0x74), tz = ap_f(e + 0x78), dist = sqrtf(bd);
    if (g_frame - target_since > 14400) {   /* 4 minutes on one guard: leave it a while */
        ap_gskip[ap_gslot(e)] = g_frame + 5400; LOG("autopilot: guard %08x not reached in 14400 frames, skipped\n", e);
        tgt = 0; *p = out; return;
    }
    int attack = dist < 220.f && fabsf(ty - y) < 200.f;   /* not one on a roof above, or below */
    float want;
    u16 b = 0;
    if (attack) { want = ap_yaw_of(tx - x, tz - z); step_d = -1; replan = 1; wd_at = g_frame; wd_x = x; wd_z = z; }
    else if (g_frame < back_until) { want = back_yaw; wd_at = g_frame; wd_x = x; wd_z = z; }   /* stepping back from a wall */
    else {
        /* no progress at all for 150 frames (pressed to a wall, on a cell corner): the step fails */
        if (g_frame - wd_at >= 150) {
            if (sqrtf((x - wd_x) * (x - wd_x) + (z - wd_z) * (z - wd_z)) < 60.f && step_d >= 0) step_at = 0;
            wd_at = g_frame; wd_x = x; wd_z = z;
        }
        /* the step in progress: arrived in its cell, or failed (45 frames moving under 40 units, or 75 frames) */
        if (step_d >= 0) {
            int nx = step_cx + ap_dx[step_d], nz = step_cz + ap_dz[step_d];
            float moved = sqrtf((x - step_x) * (x - step_x) + (z - step_z) * (z - step_z));
            if (cx == nx && cz == nz && moved > 20.f) step_d = -1;
            else if ((cx != step_cx || cz != step_cz) && moved > 40.f) { step_d = -1; replan = 1; }   /* somewhere else */
            else if ((g_frame - step_at > 45 && moved < 40.f) || g_frame - step_at > 75) {   /* on a cell edge Rin may flicker between two cells; or she slides along a wall */
                /* a guard near Rin (a fight, or one in the way) does not make a wall */
                int foe_near = 0;
                for (int i = 0; i < ap_nfoe; i++) if (ap_f(ap_foe[i] + 0xa0) > 0) {
                    float dx = ap_f(ap_foe[i] + 0x70) - x, dy = ap_f(ap_foe[i] + 0x74) - y, dz = ap_f(ap_foe[i] + 0x78) - z;
                    if (dx * dx + dz * dz < 400.f * 400.f && fabsf(dy) < 200.f) foe_near = 1;
                }
                int was = nblock;
                if (!foe_near) {
                    if (ap_tried[step_cx][step_cz] & (1 << step_d)) { ap_block[step_cx][step_cz] |= 1 << step_d; nblock++; }
                    else ap_tried[step_cx][step_cz] |= 1 << step_d;
                }
                if (g_log_pad || (nblock != was && nblock % 20 == 1))
                    LOG("autopilot: frame %llu step %d,%d dir %d failed (%d blocked)\n", (unsigned long long)g_frame, step_cx, step_cz, step_d, nblock);
                /* step back 15 frames, then plan again: a retry then starts with a run-up */
                back_yaw = ap_yaw_of((float)-ap_dx[step_d], (float)-ap_dz[step_d]);
                back_until = g_frame + 15; step_d = -1; replan = 1;
                *p = out; return;
            }
        }
        if (step_d < 0) {
            int gx = ap_cx(tx), gz = ap_cz(tz);
            if (!replan && ap_plen > 1 && ap_path[0] == (cx | cz << 8)) { memmove(ap_path, ap_path + 1, (ap_plen - 1) * sizeof ap_path[0]); ap_plen--; }
            else if (!(gx == cx && gz == cz)) {
                int ok = ap_plan(cx, cz, gx, gz);
                if (!ok) {   /* walled in: forget the walls within 6 cells and try again */
                    for (int i = cx - 6; i <= cx + 6; i++) for (int k = cz - 6; k <= cz + 6; k++)
                        if (i >= 0 && k >= 0 && i < AP_G && k < AP_G) ap_block[i][k] = ap_tried[i][k] = 0;
                    LOG("autopilot: frame %llu no path to guard %08x: walls near Rin forgotten\n", (unsigned long long)g_frame, e);
                    ok = ap_plan(cx, cz, gx, gz);
                }
                if (!ok) {
                    ap_gskip[ap_gslot(e)] = g_frame + 3600; LOG("autopilot: frame %llu no path to guard %08x, skipped\n", (unsigned long long)g_frame, e);
                    tgt = 0; *p = out; return;
                }
                replan = 0;
            } else {
                ap_plen = 0;
                if (fabsf(ty - y) >= 200.f) {   /* under (or over) a guard on a roof: not reachable this way */
                    ap_gskip[ap_gslot(e)] = g_frame + 3600;
                    LOG("autopilot: frame %llu guard %08x is %.0f above/below Rin, skipped\n", (unsigned long long)g_frame, e, y - ty);
                    tgt = 0; *p = out; return;
                }
            }
            if (ap_plen) {
                int n = ap_path[0], nx = n & 255, nz = n >> 8;
                for (int d = 0; d < 8; d++) if (cx + ap_dx[d] == nx && cz + ap_dz[d] == nz) step_d = d;
                if (step_d >= 0) {
                    step_cx = cx; step_cz = cz; step_at = g_frame; step_x = x; step_z = z;
                    step_jump = (ap_tried[cx][cz] >> step_d) & 1; jump_at = 0;
                } else replan = 1;
            }
        }
        if (step_d >= 0) {
            /* aim between the next cell's centre and the one after it, when there is one */
            float ax = ap_wx(ap_path[0] & 255), az = ap_wz(ap_path[0] >> 8);
            if (ap_plen > 1) { ax = (ax + ap_wx(ap_path[1] & 255)) / 2; az = (az + ap_wz(ap_path[1] >> 8)) / 2; }
            want = ap_yaw_of(ax - x, az - z);
            /* the retry: a running jump, taken 45 units before the next cell's centre (about 20 before its edge) */
            if (step_jump && !jump_at && (ap_wx(ap_path[0] & 255) - x) * (ap_wx(ap_path[0] & 255) - x) + (ap_wz(ap_path[0] >> 8) - z) * (ap_wz(ap_path[0] >> 8) - z) < 45.f * 45.f) jump_at = g_frame;
            if (jump_at && g_frame - jump_at < 8) b |= B_CROSS;
        } else want = ap_yaw_of(tx - x, tz - z);
    }
    if (attack && (g_frame & 7) < 4) b |= B_SQUARE;
    float a = ap_wrap(want - cam);
    float mag = attack && dist < 120.f ? 0.4f : 1.f;   /* close: a small push only turns toward the guard */
    out.lx = (u8)(128 + 127 * mag * sinf(a)); out.ly = (u8)(128 - 127 * mag * cosf(a));
    out.buttons = b;
    if (g_frame - last_frame >= 60) {
        last_frame = g_frame;
        LOG("autopilot: f %llu rin %.0f %.0f %.0f hp %.1f | guard %08x %.0f away hp %.1f | path %d\n", (unsigned long long)g_frame,
            x, y, z, hp, e, dist, ap_f(e + 0xa0), ap_plen);
    }
    *p = out;
}

/* AP_RECORD=<path prefix> (hand play, read once; give a full path: the game changes into its disc folder):
   while player 1's character is in a level (found within 30 frames), every frame writes "frame x y z heading health buttons lx ly"
   to <prefix>-<date>-<time>.txt (one file per game start, opened in the first level; each new character block,
   a retry or another level, starts with a "# block" line), so a hand-played route can be followed later
   (NOTES "Autopilot"). Buttons are the PS2 pad bits as the game gets them (B_ values), sticks 0..255. */
static void ap_record(const pad_in *p) {
    static int on = -1; static FILE *f; static u64 last_scan, done_frame = ~0ull; static u32 block;
    static char prefix[512];
    if (on < 0) {
        const char *e = getenv("AP_RECORD");
        on = e && *e && strlen(e) < sizeof prefix - 40;
        if (on) strcpy(prefix, e);
    }
    if (!on || done_frame == g_frame) return;
    done_frame = g_frame;
    /* a scan when the character's block stops matching, or every 30 frames while there is none (menus) */
    if ((ap_rin && !ap_isobj(ap_rin, AP_RIN_T)) || (!ap_rin && g_frame - last_scan >= 30)) { ap_scan(); last_scan = g_frame; }
    if (!ap_rin) return;
    u32 r = ap_rin;
    float x = ap_f(r + 0x70), y = ap_f(r + 0x74), z = ap_f(r + 0x78);
    if (!ap_ok(x) || !ap_ok(y) || !ap_ok(z)) return;
    if (!f) {
        SYSTEMTIME t; GetLocalTime(&t);
        char nm[600];
        snprintf(nm, sizeof nm, "%s-%04d%02d%02d-%02d%02d%02d.txt", prefix, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        f = fopen(nm, "w");
        if (!f) { LOG("record: cannot write %s; recording off\n", nm); on = 0; return; }
        fprintf(f, "# tenchu route v1: frame x y z heading health buttons lx ly\n");
        LOG("record: player 1 route to %s from frame %llu\n", nm, (unsigned long long)g_frame);
    }
    if (r != block) {   /* a new level, a retry: the follow mode splits attempts here */
        block = r;
        fprintf(f, "# block %08x frame %llu\n", r, (unsigned long long)g_frame);
        LOG("record: character block %08x from frame %llu\n", r, (unsigned long long)g_frame);
    }
    fprintf(f, "%llu %.1f %.1f %.1f %.3f %.1f %04x %u %u\n", (unsigned long long)g_frame, x, y, z,
            ap_f(r + 0x64), ap_f(r + 0xa0), p->buttons, p->lx, p->ly);
    fflush(f);   /* every line: a crash or a forced end loses nothing (60 small writes a second) */
}

/* one player's input; returns whether that player's pad is plugged in */
static int read_host(int port, pad_in *p) {
    p->buttons = 0; p->lx = p->ly = p->rx = p->ry = 0x80; memset(p->press, 0, sizeof p->press);
    if (nscripts[port] < 0) script_load(port);
    for (int i = 0; i < nscripts[port]; i++) if (scripts[port][i].frame <= g_frame) {
        u8 st = scripts[port][i].sticks;
        p->buttons = scripts[port][i].buttons;
        p->ly = stick(st & 1, st & 2); p->lx = stick(st & 4, st & 8);
        p->ry = stick(st & 16, st & 32); p->rx = stick(st & 64, st & 128);
    }
    xi_state x;
    if (port == 1) {
        int connected = nscripts[1] > 0;
        int sl = player_slot(1); if (sl >= 0 && xi_read(sl, &x)) { gamepad_in(p, &x); connected = 1; }
        muted[1] &= p->buttons; p->buttons &= (u16)~muted[1];
        return connected;
    }

    extern int gsgl_has_focus(void);
    if (gsgl_has_focus()) {
        extern int gsgl_mouse_buttons(void); int mouse_ok = gsgl_mouse_buttons();
#define K(vk) ((GetAsyncKeyState(vk) & 0x8000) && ((vk) > VK_XBUTTON2 || mouse_ok))
        const u16 *bit = ctl_bit;
#define KB(b) ((g_cfg.keys[b][0] && K(g_cfg.keys[b][0])) || (g_cfg.keys[b][1] && K(g_cfg.keys[b][1])))
        for (int k = 0; k < 16; k++) if (KB(k)) p->buttons |= bit[k];
        static const int arrow[4] = { VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT };   /* CFG_UP to CFG_RIGHT */
        for (int k = 0; k < 4; k++) if (K(arrow[k]) && cfg_arrow_free(arrow[k])) p->buttons |= bit[CFG_UP + k];
        int l = KB(CFG_LS_LEFT), r = KB(CFG_LS_RIGHT), u = KB(CFG_LS_UP), d = KB(CFG_LS_DOWN);
        if (l || r) p->lx = stick(l, r);
        if (u || d) p->ly = stick(u, d);
        l = KB(CFG_RS_LEFT); r = KB(CFG_RS_RIGHT); u = KB(CFG_RS_UP); d = KB(CFG_RS_DOWN);
        if (l || r) p->rx = stick(l, r);
        if (u || d) p->ry = stick(u, d);
#undef KB
#undef K
    }

    { int sl = player_slot(0); if (sl >= 0 && xi_read(sl, &x)) gamepad_in(p, &x); }
    muted[0] &= p->buttons; p->buttons &= (u16)~muted[0];
    {   /* mouse look: this frame's movement turns the camera itself (cam_look) */
        extern int gsgl_mouse_captured(void); extern volatile LONG g_mouse_dx, g_mouse_dy, g_mouse_releases;
        static LONG rel; LONG r = g_mouse_releases;
        if (r != rel || p->ry != 0x80) { rel = r; cam_release(); }   /* let go since the last frame, or the stick tilts */
        if (gsgl_mouse_captured()) {
            long mx = InterlockedExchange(&g_mouse_dx, 0), my = InterlockedExchange(&g_mouse_dy, 0);
            float k = (float)g_cfg.mouse_sens * 0.0004f;   /* radians per count: 4 = 0.09 degrees */
            cam_look((float)mx * k, p->ry != 0x80 ? 0.f : (float)-my * k);
        } else if (cam_test) cam_look(0.f, 0.f);
        else cam_release();
        sneak_stick(p);
    }
    p->buttons |= (u16)intro_press();
    if (autopilot_on < 0) { const char *e = getenv("AUTOPILOT"); autopilot_on = e && nscripts[0] > 0 ? atoi(e) : 0; }
    if (autopilot_on) autopilot(p);
    ap_record(p);
    {   /* CAM_TEST=<frame>:<yaw degrees>[:<pitch degrees>] (debug, read once): one camera turn at that frame */
        static int ct = -1; static unsigned long long ct_f; static float ct_y, ct_p;
        if (ct < 0) { const char *e = getenv("CAM_TEST"); ct = e && sscanf(e, "%llu:%f:%f", &ct_f, &ct_y, &ct_p) >= 2; }
        if (ct > 0 && g_frame + 2 == ct_f) cam_test = 1;   /* cam_look has seen the view before the turn */
        if (ct > 0 && g_frame == ct_f) {
            ct = 0; cam_look(ct_y * 0.0174533f, ct_p * 0.0174533f);
            LOG("cam: test turn %.1f, %.1f at frame %llu: %s (object %08x)\n", ct_y, ct_p, (unsigned long long)g_frame, cam_find() ? "done" : "no camera", cam_find());
        }
    }
    return 1;
}

/* every Xbox input as 0..255 (config.h PS_): buttons 0 or 255, triggers as read,
   stick directions past the dead zone (so a resting stick does not override the
   keyboard) as the distance from the centre */
static void pad_sources(const xi_state *x, u8 v[PS_N]) {
    memset(v, 0, PS_N);
    static const struct { WORD xb; u8 s; } bt[] = {
        { 0x0001, PS_DUP }, { 0x0002, PS_DDOWN }, { 0x0004, PS_DLEFT }, { 0x0008, PS_DRIGHT },
        { 0x0010, PS_START }, { 0x0020, PS_BACK }, { 0x0040, PS_LS }, { 0x0080, PS_RS },
        { 0x0100, PS_LB }, { 0x0200, PS_RB }, { 0x1000, PS_A }, { 0x2000, PS_B }, { 0x4000, PS_X }, { 0x8000, PS_Y },
    };
    for (unsigned k = 0; k < sizeof bt / sizeof bt[0]; k++) if (x->g.buttons & bt[k].xb) v[bt[k].s] = 255;
    v[PS_LT] = x->g.lt; v[PS_RT] = x->g.rt;
    /* past the deadzone the travel is rescaled to 1..255: the raw value (r >> 7) jumped
       from 0 to ~61 at the deadzone edge, a 30-count step in the PS2 axis (Codex) */
#define DIR(raw, dz, neg, pos) do { int r_ = (raw); if (r_ < -32767) r_ = -32767; \
        if (r_ > (dz)) v[pos] = (u8)(1 + (r_ - (dz)) * 254 / (32767 - (dz))); \
        else if (r_ < -(dz)) v[neg] = (u8)(1 + (-r_ - (dz)) * 254 / (32767 - (dz))); } while (0)
    /* the dead zone: XInput's own values, or the deadzone setting (percent of the travel) for both sticks */
    int dl = g_cfg.deadzone < 0 ? 7849 : g_cfg.deadzone * 32767 / 100, dr = g_cfg.deadzone < 0 ? 8689 : dl;
    DIR(x->g.lx, dl, PS_LSL, PS_LSR); DIR(x->g.ly, dl, PS_LSD, PS_LSU);   /* XInput y: up is positive */
    DIR(x->g.rx, dr, PS_RSL, PS_RSR); DIR(x->g.ry, dr, PS_RSD, PS_RSU);
#undef DIR
}
/* how far an input must go to count as a press of a PS2 button */
static int press_threshold(int s) {
    if (s == PS_LT || s == PS_RT) return 30;
    if (s >= PS_LSU) return 51;                   /* a stick direction: about 40% of full travel (rescaled values) */
    return 1;
}

static void gamepad_in(pad_in *p, const xi_state *xp) {
    u8 v[PS_N]; pad_sources(xp, v);
    for (int b = 0; b < 16; b++) {               /* buttons: pressed past the threshold, pressure = the value */
        for (int k = 0; k < 2; k++) {
            int s = g_cfg.padmap[b][k];
            if (s <= PS_NONE || s >= PS_N || v[s] < press_threshold(s)) continue;
            int bit = __builtin_ctz(ctl_bit[b]);
            p->buttons |= ctl_bit[b];
            if (v[s] > p->press[bit]) p->press[bit] = v[s];
        }
    }
    /* stick directions: the strongest input bound to each; only a moved stick overrides the keyboard */
    u8 d[8];
    for (int i = 0; i < 8; i++) {
        d[i] = 0;
        for (int k = 0; k < 2; k++) {
            int s = g_cfg.padmap[CFG_LS_UP + i][k];
            if (s > PS_NONE && s < PS_N && v[s] > d[i]) d[i] = v[s];
        }
    }
#define AX(neg, pos) ({ int a_ = 128 + ((int)(pos) - (int)(neg)) * 128 / 255; a_ < 0 ? 0 : a_ > 255 ? 255 : a_; })
    if (d[0] || d[1]) p->ly = (u8)AX(d[0], d[1]);   /* PS2 y: 0 is up */
    if (d[2] || d[3]) p->lx = (u8)AX(d[2], d[3]);
    if (d[4] || d[5]) p->ry = (u8)AX(d[4], d[5]);
    if (d[6] || d[7]) p->rx = (u8)AX(d[6], d[7]);
#undef AX
}

/* menu.c (remapping): the Xbox input player 1 presses hardest now, PS_NONE if none.
   Analog inputs count from half way, so a resting stick or trigger is never taken. */
int pad_capture(void) {
    if (!xi_tried) xi_load();
    if (!xi_get) return PS_NONE;
    int best = PS_NONE, bv = 0;
    for (int s = 0; s < 2; s++) {
        if (!slot_plays(s)) continue;   /* only the players' pads (Codex: a disabled second pad could bind) */
        xi_state x;
        if (pad_get((DWORD)s, &x) != 0) continue;
        u8 v[PS_N]; pad_sources(&x, v);
        for (int k = 1; k < PS_N; k++) {
            int need = (k == PS_LT || k == PS_RT) ? 160 : k >= PS_LSU ? 129 : 1;   /* sticks: ~62% of travel (rescaled) */
            if (v[k] >= need && v[k] > bv) { bv = v[k]; best = k; }
        }
        if (best) break;
    }
    return best;
}

/* menu.c (closing): 1 while any input of the menu's pads is past its press
   threshold, triggers and stick directions included, so a held input (a trigger
   just bound to the throttle, say) does not reach the game on resume */
int pad_owned_active(void) {
    if (!xi_tried) xi_load();
    if (!xi_get) return 0;
    for (int i = 0; i < 2; i++) {
        if (!slot_plays(i)) continue;
        xi_state x;
        if (pad_get((DWORD)i, &x) != 0) continue;
        u8 v[PS_N]; pad_sources(&x, v);
        for (int s = 1; s < PS_N; s++) if (v[s] >= press_threshold(s)) return 1;
    }
    return 0;
}

/* ---- the DMA'd frame ------------------------------------------------------- */
static void put8(u32 a, u8 v) { mw8(a, v); }

static void write_frame(int port, int slot, const pad_in *in, int plugged) {
    u32 base = area[port][slot];
    if (!base) return;
    u32 n = ++frame_no[port][slot];
    u32 f = base + 128 * (n & 1);
    for (u32 k = 0; k < 128; k += 4) mw32(f + k, 0);
    mw32(f + 0x58, n);
    put8(f + 0x72, 1);                 /* currentTask: info ready */
    put8(f + 0x71, 0);                 /* reqState: complete */
    if (slot != 0 || !plugged) {       /* nothing plugged in */
        put8(f + 0x70, 0);
        return;
    }
    u8 id = !analog[port] ? 0x41 : pressure_mode[port] ? 0x79 : 0x73;
    put8(f + 0x70, 6);                 /* stable */
    put8(f + 0x64, 2);                 /* modeConfig: mode info read */
    put8(f + 0x65, id);
    put8(f + 0x66, 3);                 /* model: DualShock 2 */
    put8(f + 0x67, 1);
    mw16(f + 0x50, 4); mw16(f + 0x52, 7);     /* modeTable: digital, dualshock */
    put8(f + 0x68, 2);
    put8(f + 0x69, analog[port] ? 1 : 0);
    put8(f + 0x6a, 2);                 /* two motors */
    put8(f + 0x30, 0); put8(f + 0x31, 1); put8(f + 0x32, 0); put8(f + 0x33, 1);       /* small: on/off */
    put8(f + 0x34, 0); put8(f + 0x35, 1); put8(f + 0x36, 1); put8(f + 0x37, 0x14);    /* large: 8-bit level */
    put8(f + 0x6b, 1);
    put8(f + 0x40, 0); put8(f + 0x41, 1); put8(f + 0x42, 0); put8(f + 0x43, 0);
    put8(f + 0x6e, (u8)mode_lock[port]);
    /* button mask (padInfoPressMode, EE fn 1d9ca0): a DualShock 2 always has the 18
       pressure-capable buttons; the game's pad setup (fn 112d98 step 70) gives up without */
    put8(f + 0x79, 0xff); put8(f + 0x7a, 0xff); put8(f + 0x7b, 0x03);

    u16 b = (u16)~in->buttons;
    u8 d[32]; memset(d, 0, sizeof d);
    d[0] = 0; d[1] = id; d[2] = (u8)b; d[3] = (u8)(b >> 8);
    u32 len = 4;
    if (id != 0x41) {
        d[4] = in->rx; d[5] = in->ry; d[6] = in->lx; d[7] = in->ly;
        len = 8;
    }
    if (id == 0x79) {
        static const u16 order[12] = { B_RIGHT, B_LEFT, B_UP, B_DOWN, B_TRIANGLE, B_CIRCLE,
                                       B_CROSS, B_SQUARE, B_L1, B_R1, B_L2, B_R2 };
        for (int k = 0; k < 12; k++) {   /* pressure: an analog input's amount, else full */
            u8 pr = in->press[__builtin_ctz(order[k])];
            d[8 + k] = (in->buttons & order[k]) ? (pr ? pr : 0xff) : 0;
        }
        len = 20;
    }
    for (int k = 0; k < 32; k++) put8(f + k, d[k]);
    mw32(f + 0x60, len);
}

void pad_vsync(void) {
    static u16 last[2]; static int was[2] = { -1, -1 };
    for (int p = 0; p < 2; p++) {
        pad_in in;
        int plugged = read_host(p, &in);
        if (g_log_pad && in.buttons != last[p]) LOG("pad: player %d frame %llu buttons %04x\n", p + 1, (unsigned long long)g_frame, in.buttons);
        if (plugged != was[p] && (p || g_log_pad)) LOG("pad: player %d pad %s at frame %llu\n", p + 1, plugged ? "plugged in" : "unplugged", (unsigned long long)g_frame);
        last[p] = in.buttons; was[p] = plugged;
        for (int s = 0; s < 4; s++) write_frame(p, s, &in, plugged);
    }
    {   /* vibration (wrc.ini rumble = 0 turns it off) */
        static int hooked; static u64 test_at;
        if (!hooked) {
            hooked = 1; atexit(rumble_stop_all);
            const char *e = getenv("PAD_RUMBLE_TEST");   /* debug: frame to call the game's vibrate fn */
            if (e) test_at = strtoull(e, 0, 10);
        }
        if (test_at && g_frame == test_at) {   /* fn 16bb80(player 0, large motor, 255); debug only: safe because 16bb80 makes no blocking syscall */
            ee_state save = ee;
            GD(4) = 0; GD(5) = 1; GD(6) = 255; GD(29) -= 0x1000;
            LOG("pad: rumble test call at frame %llu\n", (unsigned long long)g_frame);
            ee_call(0x0016bb80);
            ee = save;
        }
        u16 v[4] = { 0, 0, 0, 0 };
        for (int p = 0; p < 2; p++) {
            int idx = player_slot(p);
            if (idx >= 0 && g_cfg.rumble && was[p] == 1) v[idx] |= rumble_read(p);
        }
        for (int i = 0; i < 2; i++) rumble_send(i, v[i]);
    }
}

/* padman RPC: buf is the 128-byte request/reply in IOP RAM (sif.c server buffer).
 * Command numbers and reply offsets as the game's libpad sends and reads them
 * (fn 1d9008 open, 1d98f0 setMainMode, 1d9a60 setActAlign, 1d9bf0 setButtonInfo,
 * 1d9e80 getPortMax, 1d9ee8 getSlotMax, 1d91f0 close, 1d9f50 version):
 *   1 open(port, slot, -, area)   +12 result, +20 IOP address of the 64-byte act buffer
 *   6 setMainMode(mode, lock), 8 setActAlign(data[6] at +12): result at +20;
 *   10 setButtonInfo(mask): result at +16 (1 = accepted; the game then waits on the
 *       frame's reqState)
 *   12 getPortMax, 13 getSlotMax(port), 14 close, 16 init, 18 version: result at +12
 * The button mask (padInfoPressMode) is read from the frame (+0x79), not by RPC. */
void pad_rpc(u8 *buf) {
    u32 w[8]; memcpy(w, buf, 32);
    u32 cmd = w[0], port = w[1] & 1, slot = w[2] & 3, ret = 1, ret20 = 1;
    u32 iop = (u32)(buf - iop_ram);
    switch (cmd) {
    case 1:                                                              /* open */
        area[port][slot] = w[4]; frame_no[port][slot] = 0;
        if (slot == 0) {
            act_buf[port] = iop + 0x800 + 64 * port;                     /* free space in the server buffer */
            for (u32 k = 0; k < 64; k += 4) iw32(act_buf[port] + k, 0);
            ret20 = act_buf[port];
        } else ret20 = 0;
        break;
    case 6:                                                              /* setMainMode(port, slot, mode, lock) */
        if (slot == 0) { analog[port] = w[3] != 0; mode_lock[port] = w[4] == 3; if (!analog[port]) pressure_mode[port] = 0; }
        else ret20 = 0;
        break;
    case 8:                                                              /* setActAlign(port, slot, data[6]) */
        if (slot == 0) memcpy(act_align[port], buf + 12, 6); else ret20 = 0;
        break;
    case 10:                                                             /* setButtonInfo(port, slot, mask) */
        if (slot == 0) pressure_mode[port] = (w[3] & 0x3ffff) != 0; else ret20 = 0;
        break;
    case 12: ret = 2; break;                                             /* getPortMax */
    case 13: ret = 1; break;                                             /* getSlotMax */
    case 14:                                                             /* close */
        area[port][slot] = 0;
        if (slot == 0) act_buf[port] = 0;
        break;
    case 16: ret = 1; break;                                             /* init */
    case 18: memset(buf, 0, 128); ret = 0x400; break;                    /* module version */
    default: break;                                                      /* 11 vref, 20 end */
    }
    if (g_log_pad || (cmd != 6 && cmd != 8 && cmd != 10))
        LOG("pad: cmd %u port %u slot %u args %08x %08x -> %#x / %#x\n", cmd, port, slot, w[3], w[4], ret, ret20);
    memcpy(buf + 12, &ret, 4);
    if (cmd == 1 || cmd == 6 || cmd == 8) memcpy(buf + 20, &ret20, 4);
    if (cmd == 10) memcpy(buf + 16, &ret20, 4);
}
