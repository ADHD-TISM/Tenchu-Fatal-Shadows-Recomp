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
void pad_menu_closed(void) {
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
    if (port == 0) return g_cfg.pad2 == 2 ? -1 : 0;
    return g_cfg.pad2 == 0 ? -1 : g_cfg.pad2 == 2 ? 0 : 1;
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

/* menu.c: the raw XInput buttons of the first two pads (the menu reads them even
   with gamepad = 0 while it is open, so a pad can always leave it), and a stop
   for the motors while the game is paused */
/* the XInput slots the menu owns: the players' pads, or slot 0 while it is open
   with gamepad = 0; [1] is -1 when it would repeat [0] */
static void menu_slots(int slot[2]) {
    extern volatile int g_menu_open;
    slot[0] = slot[1] = -1;
    if (g_cfg.gamepad) { slot[0] = player_slot(0); slot[1] = player_slot(1); }
    else if (g_menu_open) slot[0] = 0;
    if (slot[1] == slot[0]) slot[1] = -1;
}
/* per pad: b[0], b[1] the buttons of the menu's two pads (a chord such as
   Start+Back is only one pad's, never two pads' merged: Codex) */
int pad_menu_buttons2(int b2[2]) {
    b2[0] = b2[1] = 0;
    if (!xi_tried) xi_load();
    if (!xi_get) return 0;
    plat_sdlpad_pump();      /* the menu pauses the game: no vblank does it then */
    extern volatile int g_menu_open;
    int slot[2]; menu_slots(slot);
    /* only slots pad_vsync found a pad in (it keeps the miss count); while the
       game is paused g_frame stands still, so an empty slot is tried once a
       second by the clock instead */
    static DWORD menu_retry_at[4]; static unsigned char waiting[4]; DWORD t = GetTickCount();
    for (int k = 0; k < 2; k++) {
        int s = slot[k];
        if (s < 0) continue;
        /* paused: a slot whose read failed waits a second (the difference is only taken
           while waiting, 1 s from the failure, so the 49.7-day tick wrap cannot block it) */
        if (g_menu_open ? waiting[s] && (int)(t - menu_retry_at[s]) < 0 : !xi_present[s]) continue;
        xi_state x;
        if (pad_get((DWORD)s, &x) == 0) { b2[k] = x.g.buttons; waiting[s] = 0; }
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

/* AUTOPILOT=1 (test runs with PAD_SCRIPT only): steers player 1's car along
   the road so a scripted run can finish a stage. The script still holds X
   (throttle); the autopilot sets the left stick X and lets go of X in sharp
   bends. Data (NOTES "Autopilot"):
   - car world matrix: *(u32*)0x22e664 -> rows right +0x00, up +0x10,
     forward +0x20, position +0x30 (Y up, 1 unit ~ 1 m);
   - road lines: a heap table of 8-64 pointers to parallel lines across the
     road (vec4 x y z w, 1000-1200 points ~5 units apart (1007 on Monaco SS1), in driving order).
     No static pointer leads to it on every stage, so EE RAM is scanned for
     it: the table whose middle line passes nearest the car (under 40 units).
     The middle line is the path. */
static int autopilot_on = -1;
#define AP_RAM ((u64)sizeof ee_ram)
/* an EE address (any segment mirror) whose len bytes lie in RAM above 1 MB */
static int ap_in(u32 a, u32 len) { u64 pa = a & 0x1fffffffu; return pa >= 0x100000 && pa + len <= AP_RAM; }
static u32 ap_rd(u32 a) { u64 pa = a & 0x1fffffffu; return pa + 4 <= AP_RAM ? *(u32 *)(ee_ram + pa) : 0; }
static const float *ap_vec(u32 a) { return (const float *)(ee_ram + (a & 0x1fffffffu)); }   /* only after ap_in */
static int ap_finite(const float *v) { for (int i = 0; i < 3; i++) if (!(v[i] > -1e6f && v[i] < 1e6f)) return 0; return 1; }

/* a road line starts here: 16-aligned, 4 finite points at most 100 units apart,
   not all repeats (the first gap is ~50 units on Monaco SS5, outer lines repeat points) */
static int ap_isline(u32 a) {
    if ((a & 15) || !ap_in(a, 16 * 8)) return 0;
    const float *v = ap_vec(a);
    int moves = 0;
    for (int k = 0; k < 3; k++) {
        const float *p = v + 4 * k, *q = p + 4;
        if (!ap_finite(p) || !ap_finite(q)) return 0;
        float dx = q[0] - p[0], dy = q[1] - p[1], dz = q[2] - p[2], d = dx * dx + dy * dy + dz * dz;
        if (d > 10000.f) return 0;
        moves |= d > 0.25f;
    }
    return moves;
}

/* points in a line: until a gap over 100 units, a bad value or the end of RAM
   (outer lines repeat points) */
static int ap_npts(u32 a) {
    u64 room = (AP_RAM - (a & 0x1fffffffu)) / 16;
    int max = room < 16384 ? (int)room : 16384, n = 1;
    const float *L = ap_vec(a);
    for (; n < max; n++) {
        const float *p = L + 4 * (n - 1), *q = L + 4 * n;
        if (!ap_finite(q)) break;
        float dx = q[0] - p[0], dz = q[2] - p[2];
        if (dx * dx + dz * dz > 10000.f) break;
    }
    return n;
}

/* squared distance from (cx, cz) to the nearest of np points of line L */
static float ap_near(const float *L, int np, float cx, float cz, int *at) {
    float best = 1e30f; int bi = 0;
    for (int i = 0; i < np; i++) {
        float dx = L[4 * i] - cx, dz = L[4 * i + 2] - cz, d = dx * dx + dz * dz;
        if (d < best) { best = d; bi = i; }
    }
    if (at) *at = bi;
    return best;
}

/* scan EE RAM for the road-line table nearest the car; 0 if none */
static u32 ap_scan(float cx, float cz, int *nl) {
    const u32 *w = (const u32 *)ee_ram;
    u32 nw = (u32)(AP_RAM / 4), pick = 0; float pick_d = 1600.f;
    for (u32 k = 0x100000 / 4; k < nw; k++) {
        if (!ap_isline(w[k])) continue;
        u32 j = k;
        while (j < nw && j - k < 64 && ap_isline(w[j])) j++;
        u32 n = j - k;
        if (n >= 8) {
            u32 mid = w[k + n / 2];
            int np = ap_npts(mid);
            if (np >= 400) {                  /* stage lines run ~1000 points; menu-time data ~200 */
                int at; float d = ap_near(ap_vec(mid), np, cx, cz, &at);
                if (d < pick_d && at < np - 3) { pick_d = d; pick = k * 4; *nl = (int)n; }   /* not one the car has reached the end of */
            }
        }
        k = j - 1;   /* the loop's k++ then looks at w[j] (a full 64-pointer run may go on) (Codex) */
    }
    return pick;
}

static void autopilot(pad_in *p) {
    static u32 tab, last_line; static int nl, idx, done, lost, driven, stopped, at_end; static float px, pz, speed;
    static u64 last_log, last_scan, held_since;
    static u32 rc_last; static int rc_still, rev_left, rev_tries, rev_bi, still_f, rev_mode; static float ax, az;
    /* AUTOPILOT=2, rally mode: the script only has to reach the first stage.
       From the first race clock on, the autopilot drives each stage and plays
       the menus between stages itself (Single rally, NOTES "Autopilot"):
       state 0 waits for a race clock that starts (counting up from under 1200
       frames, 30 frames running); 1 drives (X held); 2, from the finish:
       X at +270 (results), X at +570 (replay menu), Down x4, X at +720
       ("continue rally"); then 0 again with X every 300 frames (name entry
       "ok", "continue", rally results, stage map, setup, "start race"). */
    static int rstate; static u64 rt0; static u32 rw_last; static int rw_run, rstage;
    if (autopilot_on == 2) {
        if (rstate == 1 && done) {
            if (rc_still >= 30) {
                rstate = 2; rt0 = g_frame; done = 0;
                LOG("autopilot: rally: stage %d over at frame %llu, menus next\n", rstage, (unsigned long long)g_frame);
            } else {   /* gave up stuck with the clock running: menu presses now would land in the race (Codex) */
                rstate = 3;
                LOG("autopilot: rally: gave up on stage %d at frame %llu (stuck); the pad stays at rest\n", rstage, (unsigned long long)g_frame);
            }
        }
        if (rstate == 3) { p->buttons = 0; return; }
        if (rstate == 1) p->buttons |= B_CROSS;
        else {
            u64 t = g_frame - rt0; u16 b = 0;
            if (rstate == 2) {
                static const struct { u16 at, b; } seq[] = {
                    { 270, B_CROSS }, { 570, B_CROSS }, { 620, B_DOWN }, { 640, B_DOWN }, { 660, B_DOWN }, { 680, B_DOWN }, { 720, B_CROSS } };
                for (unsigned i = 0; i < sizeof seq / sizeof seq[0]; i++) if (t >= seq[i].at && t < seq[i].at + 6u) b = seq[i].b;
                if (t >= 726) { rstate = 0; rt0 = g_frame; }
            } else if (rstage && t >= 300 && t % 300 < 6) b = B_CROSS;
            if (rstage) p->buttons = b;   /* between stages the autopilot owns the pad; before the first, the script */
            /* a new stage: its race clock counts up from near 0 */
            u32 car0 = ap_rd(0x22e664);
            if (rstate == 0 && ap_in(car0 + 0x26c8, 8) && ap_rd(car0 + 0x26cc) == 60) {
                u32 rc = ap_rd(car0 + 0x26c8);
                /* 30 samples in a row, each 1-4 frames on from the last (Codex: no jumps, no resets) */
                rw_run = rc > rw_last && rc - rw_last <= 4 && rc < 1200 ? rw_run + 1 : 0; rw_last = rc;
                if (rw_run >= 30) {
                    rstate = 1; rstage++; rw_run = 0;
                    held_since = 0; done = driven = stopped = rc_still = rev_left = rev_tries = still_f = 0; last_line = 0;
                    tab = 0;   /* scan for this stage's road; the last stage's table may still look valid (Codex) */
                    LOG("autopilot: rally: stage %d started at frame %llu, driving\n", rstage, (unsigned long long)g_frame);
                    p->buttons = B_CROSS;
                }
            } else if (rstate == 0) rw_run = 0;   /* a bad sample breaks the run */
            if (rstate != 1) return;
        }
    }
    /* a drive is the script holding X 30 frames or more (menu taps are
       shorter); "done" (stopped 4 s after driving: the finish, or stuck) lets
       go of X until the script releases it */
    if (!(p->buttons & B_CROSS)) {
        if (held_since && driven) LOG("autopilot: script let go of X at frame %llu\n", (unsigned long long)g_frame);
        held_since = 0; done = driven = stopped = rc_still = rev_left = rev_tries = 0;
        last_line = 0;   /* the next drive (a restart may reuse the line) searches the whole line (Codex) */
        return;
    }
    if (!held_since) held_since = g_frame;
    if (done) { p->buttons &= (u16)~B_CROSS; return; }
    if (g_frame - held_since < 30) return;
    u32 car = ap_rd(0x22e664);
    if (!ap_in(car, 64)) return;
    const float *M = ap_vec(car);
    if (!ap_finite(M) || !ap_finite(M + 8) || !ap_finite(M + 12)) return;
    float cx = M[12], cz = M[14];
    /* the race clock: u32 frames at car+0x26c8 with the rate (60) after it, found
       on two stages; it runs from the countdown and stops at the finish. Read
       before the road checks, so a finish off the road counts too (Codex). */
    int clock_ok = ap_in(car + 0x26c8, 8) && ap_rd(car + 0x26cc) == 60;
    if (clock_ok) { u32 rc = ap_rd(car + 0x26c8); rc_still = rc == rc_last ? rc_still + 1 : 0; rc_last = rc; }
    else rc_still = 0;
    if (driven && clock_ok && rc_still >= 30) {
        done = 1; p->buttons &= (u16)~B_CROSS;
        LOG("autopilot: race clock stopped at frame %llu: finished, X released\n", (unsigned long long)g_frame);
        return;
    }
    /* the table: kept while its lines still look like lines; rescanned (at
       most every 120 frames) when it is gone or the car has been off it 60 frames */
    if (tab && (!ap_in(tab, 4 * (u32)nl) || !ap_isline(ap_rd(tab)) || !ap_isline(ap_rd(tab + 4 * (nl / 2))))) tab = 0;
    if ((!tab || lost >= 60 || at_end >= 30) && (!last_scan || g_frame - last_scan >= 120)) {
        last_scan = g_frame; lost = at_end = 0;
        int n = 0; u32 t = ap_scan(cx, cz, &n);
        if (t && t != tab) LOG("autopilot: road table %08x (%d lines) at frame %llu\n", t, n, (unsigned long long)g_frame);
        if (t) { tab = t; nl = n; }
    }
    if (!tab) return;
    u32 line = ap_rd(tab + 4 * (nl / 2));
    if (!ap_isline(line)) return;
    const float *L = ap_vec(line);
    int np = ap_npts(line); if (np < 8) return;
    /* nearest point: whole line on a new line, else a window from the last index */
    int lo = 0, hi = np - 1;
    if (line == last_line) { lo = idx - 20 < 0 ? 0 : idx - 20; hi = idx + 60 > np - 1 ? np - 1 : idx + 60; }
    else { last_line = line; px = cx; pz = cz; speed = 0; ax = cx; az = cz; still_f = 0; }   /* a new section of the road, or a new stage */
    int bi;
    float best = ap_near(L + 4 * lo, hi - lo + 1, cx, cz, &bi); bi += lo;
    if (best > 1600.f && (lo > 0 || hi < np - 1)) best = ap_near(L, np, cx, cz, &bi);   /* lost the car (restart, replay) */
    idx = bi;
    /* hands off whenever the car is off the road (replays, menus) */
    if (best > 1600.f) {
        lost++; px = cx; pz = cz;
        if (rev_left) { rev_left--; if (rev_mode != 2 && rev_mode != 3) p->buttons = (u16)((p->buttons & ~B_CROSS) | B_SQUARE); }   /* a manoeuvre that left the road finishes, straight (Codex) */
        return;
    }
    lost = 0; at_end = bi >= np - 3 ? at_end + 1 : 0;   /* the end of a road section: look for the next one */
    float v = sqrtf((cx - px) * (cx - px) + (cz - pz) * (cz - pz)) * 60.f;   /* units per second */
    if (v < 200.f) speed = speed * 0.9f + v * 0.1f;
    px = cx; pz = cz;
    if (speed > 5.f) driven = 1;
    stopped = driven && speed < 1.f ? stopped + 1 : 0;
    /* stuck (stopped 2 s, the clock still running): back up 2 s with Square,
       steering the other way, then drive on; 5 tries per spot (a spot = no
       progress of 20 points). Without the clock, or out of tries, stopped 4 s
       ends the drive as before. */
    /* also stuck: the car jitters against an obstacle (speed 2-3, never under 1) and
       stays within 6 units of one spot for 3 s. A back-up grows 60 frames per try. */
    if (driven && (cx - ax) * (cx - ax) + (cz - az) * (cz - az) > 36.f) { ax = cx; az = cz; still_f = 0; }
    else if (driven) still_f++;
    if (!rev_left && clock_ok && rc_still == 0 && (stopped >= 120 || still_f >= 180)) {   /* 2 s: near the finish the car stops up to ~50 frames before the clock */
        if (!rev_tries || bi > rev_bi + 20 || bi < rev_bi - 20) { rev_bi = bi; rev_tries = 0; }
        if (rev_tries < 12) {
            rev_mode = rev_tries % 6; rev_left = 120 + 60 * (rev_tries > 5 ? 5 : rev_tries); rev_tries++; stopped = 0; still_f = 0; ax = cx; az = cz;
            LOG("autopilot: stuck at frame %llu (point %d/%d, %.1f off the line): reversing, try %d\n",
                (unsigned long long)g_frame, bi, np, sqrtf(best), rev_tries);
        }
    }
    if (!rev_left && ((stopped >= 240 && (!clock_ok || rc_still > 0 || rev_tries >= 12)) || (rev_tries >= 12 && still_f >= 600))) {   /* with the clock running, 12 tries; then give up, jitter or not */
        done = 1; p->buttons &= (u16)~B_CROSS;
        LOG("autopilot: stopped 4 s at frame %llu (point %d/%d, %.1f off the line): done, X released\n",
            (unsigned long long)g_frame, bi, np, sqrtf(best));
        return;
    }
    /* target: walk the line ahead by 12 units + 0.6 s of travel */
    float ahead = 12.f + speed * 0.6f, walked = 0; int ti = bi;
    while (ti + 1 < np && walked < ahead) {
        float dx = L[4 * (ti + 1)] - L[4 * ti], dz = L[4 * (ti + 1) + 2] - L[4 * ti + 2];
        walked += sqrtf(dx * dx + dz * dz); ti++;
    }
    float tx = L[4 * ti] - cx, tz = L[4 * ti + 2] - cz;
    float fwd = M[8] * tx + M[10] * tz, side = M[0] * tx + M[2] * tz;
    float ang = atan2f(side, fwd);                          /* + = target on the car's right */
    float s = ang / 0.35f; if (s > 1) s = 1; if (s < -1) s = -1;
    if (rev_left) {   /* backing up: the nose swings toward the target; when that fails (wedged), the tries cycle: straight back, full lock forward left/right, full lock back left/right */
        rev_left--;
        static const signed char ms[6] = { 0, 0, -1, 1, -1, 1 };
        if (rev_mode == 0) s = -s; else s = (float)ms[rev_mode];
        if (rev_mode == 2 || rev_mode == 3) p->buttons |= B_CROSS;
        else p->buttons = (u16)((p->buttons & ~B_CROSS) | B_SQUARE);
    }
    int lx = 0x80 + (int)(s * 127.f); p->lx = (u8)(lx < 0 ? 0 : lx > 255 ? 255 : lx);
    if (!rev_left && fabsf(ang) > 0.5f && speed > 15.f) p->buttons &= (u16)~B_CROSS;   /* ease off in sharp bends */
    if (g_frame - last_log >= 120) {
        last_log = g_frame;
        LOG("autopilot: frame %llu lines %d pt %d/%d off %.1f speed %.1f ang %.2f lx %d pos %.0f %.0f\n",
            (unsigned long long)g_frame, nl, bi, np, sqrtf(best), speed, ang, p->lx, cx, cz);
    }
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
        if (g_cfg.pad2 && g_cfg.gamepad && xi_read(g_cfg.pad2 == 2 ? 0 : 1, &x)) { gamepad_in(p, &x); connected = 1; }
        return connected;
    }

    extern int gsgl_has_focus(void);
    if (gsgl_has_focus()) {
#define K(vk) (GetAsyncKeyState(vk) & 0x8000)
        const u16 *bit = ctl_bit;
#define KB(b) ((g_cfg.keys[b][0] && K(g_cfg.keys[b][0])) || (g_cfg.keys[b][1] && K(g_cfg.keys[b][1])))
        for (int k = 0; k < 16; k++) if (KB(k)) p->buttons |= bit[k];
        int l = KB(CFG_LS_LEFT), r = KB(CFG_LS_RIGHT), u = KB(CFG_LS_UP), d = KB(CFG_LS_DOWN);
        if (l || r) p->lx = stick(l, r);
        if (u || d) p->ly = stick(u, d);
        l = KB(CFG_RS_LEFT); r = KB(CFG_RS_RIGHT); u = KB(CFG_RS_UP); d = KB(CFG_RS_DOWN);
        if (l || r) p->rx = stick(l, r);
        if (u || d) p->ry = stick(u, d);
#undef KB
#undef K
    }

    if (g_cfg.gamepad && g_cfg.pad2 != 2 && xi_read(0, &x)) gamepad_in(p, &x);
    p->buttons |= (u16)intro_press();
    if (autopilot_on < 0) { const char *e = getenv("AUTOPILOT"); autopilot_on = e && nscripts[0] > 0 ? atoi(e) : 0;   /* 1 stage drives, 2 whole rallies */ }
    if (autopilot_on) autopilot(p);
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
    int slot[2]; menu_slots(slot);   /* only the pads the menu owns (Codex: a disabled second pad could bind) */
    for (int k = 0; k < 2; k++) {
        if (slot[k] < 0) continue;
        xi_state x;
        if (pad_get((DWORD)slot[k], &x) != 0) continue;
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
    int slot[2]; menu_slots(slot);
    for (int k = 0; k < 2; k++) {
        if (slot[k] < 0) continue;
        xi_state x;
        if (pad_get((DWORD)slot[k], &x) != 0) continue;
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
    plat_sdlpad_pump();      /* every vblank, a --turbo or --no-window run too (Codex) */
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
