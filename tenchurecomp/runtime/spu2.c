/* SPU2 output (first step: block-transfer streams only).
 *
 * Samples are produced in emulated time, 48 kHz, from ee.cycles: spu2_update()
 * (called every vblank and when the game asks for a stream position) mixes
 * up to "now" into a ring. A waveOut thread plays the ring; if it runs dry it
 * plays silence, if it overflows the oldest samples are dropped, so audio
 * never changes emulation timing.
 *
 * Block transfer (libsd sceSdBlockTrans through SDRDRV, used by the movies'
 * PCM): a looping buffer in IOP RAM, stereo 16-bit in 512-byte blocks (256
 * left samples, then 256 right). The play position is a function of time
 * since the transfer started, the same number BlockTransStatus reports to the
 * game, so the game refills the half it is told is free.
 *
 * --no-audio (g_no_audio) keeps the mixing but opens no device.
 */
#include "rt.h"
#include <windows.h>
#include <mmsystem.h>
#include <stdlib.h>

#define RATE 48000
#define RING (1 << 15)               /* stereo frames, ~0.68 s */
#define WBUF 1024                    /* frames per waveOut buffer */
#define NWBUF 8

int g_no_audio, g_log_spu;
static u32 ring[RING];               /* L in the low half, R in the high half */
static volatile u32 rd, wr;          /* frame counters; wr written by the emulator, rd by the audio thread */
static u64 mixed;                    /* frames produced since start (emulated time) */
static u64 start_cyc; static int started;

typedef struct { int on; u32 addr, size; u64 start; u16 vol_l, vol_r; u32 gen; } bt_t;
static bt_t bt[2];
u64 n_spu_frames, n_spu_underruns, n_spu_dropped;
static FILE *wav; static u32 wav_frames;
static void wav_header(void); static void wav_close(void);

static inline s16 iop16(u32 a) { s16 v; memcpy(&v, iop_ram + (a & 0x1ffffe), 2); return v; }

/* ---- block transfer streams ---------------------------------------------------- */
void spu2_block_start(int ch, u32 addr, u32 size) {
    spu2_update();
    bt[ch & 1].on = size >= 1024; bt[ch & 1].addr = addr; bt[ch & 1].size = size & ~1023u; bt[ch & 1].start = mixed; bt[ch & 1].gen++;
    if (g_log_spu) LOG("spu2: block start ch%d addr %x size %x frame %llu\n", ch, addr, size, (unsigned long long)g_frame);
}
void spu2_block_stop(int ch) { spu2_update(); bt[ch & 1].on = 0; if (g_log_spu) LOG("spu2: block stop ch%d frame %llu\n", ch, (unsigned long long)g_frame); }

/* halves of the ring played since the transfer started (the hardware raises the
 * transfer interrupt at the end of each half; EVO_OPT4's movie feeder waits on it
 * to refill the free half). *next_cyc: the EE cycle of the next half boundary.
 * Returns -1 if the channel is not playing. */
s64 spu2_block_halves(int ch, u64 *next_cyc, u32 *gen) {
    spu2_update();
    bt_t *b = &bt[ch & 1];
    if (!b->on || b->size < 8) return -1;
    *gen = b->gen;                                     /* changes at every start: a restarted ring counts from 0 */
    u64 half = b->size / 8;                            /* frames per half: size/2 bytes, 4 bytes a frame */
    u64 n = (mixed > b->start ? mixed - b->start : 0) / half;
    u64 f = b->start + (n + 1) * half;                 /* frame of the next boundary */
    *next_cyc = start_cyc + (f * 294912000ull + RATE - 1) / RATE;
    return (s64)n;
}

/* bytes played into the buffer: (half << 24) | address, as BlockTransStatus */
u32 spu2_block_status(int ch) {
    spu2_update();
    bt_t *b = &bt[ch & 1];
    if (!b->on) return 0;
    u64 frames = mixed > b->start ? mixed - b->start : 0;   /* one frame = 2 bytes of L + 2 of R = 4 bytes */
    u32 off = (u32)((frames * 4) % b->size);
    { extern u64 g_sq_cyc[8], g_sq_f[8]; extern u32 g_sq_n; u32 k = g_sq_n++ & 7; g_sq_cyc[k] = ee.cycles; g_sq_f[k] = frames; }   /* SPU_STREAM_CHECK report */
    return (off >= b->size / 2 ? 1u << 24 : 0) | ((b->addr + off) & 0xffffff);
}

/* ---- voices ----------------------------------------------------------------------
 * Register-level model driven by libsd (iop.c): sceSdSetParam/SetSwitch/
 * SetAddr land in spu2_set_param/set_switch/set_addr. Per voice: ADPCM blocks
 * of 16 bytes (shift/filter, flags 1 end, 2 repeat, 4 loop start, 28
 * samples), 4.12 pitch, linear interpolation, ADSR as on the PS1/PS2 SPU
 * (shift/step rates), fixed volumes (sweep modes not modelled yet). Not
 * modelled: reverb, noise, pitch modulation, IRQ address, volume sweeps. */
static u16 sram[1 << 20];            /* 2 MB sound RAM, halfwords */
enum { ENV_OFF, ENV_A, ENV_D, ENV_S, ENV_R };
typedef struct {
    u16 voll, volr, pitch, adsr1, adsr2;
    u32 ssa, lsa, nax;               /* halfword addresses */
    int lsa_written;                 /* software set LSA: loop-start flags no longer move it */
    int phase; s32 env; s32 env_wait;
    u32 counter; int pos; u8 flags; s16 dec[28]; s16 p1, p2; s16 h0, h1;
} voice_t;
typedef struct {
    voice_t v[24];
    u32 endx, vmixl, vmixr, vmixel, vmixer, pmon, non;
    u16 mvoll, mvolr, attr;
    u16 bvoll, bvolr;                /* core-external input (block transfer PCM) volume */
} core_t;
static core_t core[2];
static u64 n_kon, n_sweep_vol;
static s32 core_peak[2]; static u64 n_clip;   /* before master volume; frames clamped at the output */

static const int adpcm_f[5][2] = { { 0, 0 }, { 60, 0 }, { 115, -52 }, { 98, -55 }, { 122, -60 } };

static void decode_block(voice_t *v) {
    u32 a = v->nax & 0xffff8u;
    u16 h = sram[a & 0xfffff];
    int shift = h & 15, filt = (h >> 4) & 7;
    { extern u64 g_adpcm_bad, g_adpcm_blocks; g_adpcm_blocks++; if (filt > 4 || shift > 12) g_adpcm_bad++; }   /* SPU_STREAM_CHECK report */
    if (filt > 4) filt = 4;
    if (shift > 12) shift = 9;
    v->flags = (u8)(h >> 8);
    if ((v->flags & 4) && !v->lsa_written) v->lsa = a;
    for (int i = 0; i < 28; i++) {
        u16 w = sram[(a + 1 + i / 4) & 0xfffff];
        s32 s = (s16)(((w >> ((i & 3) * 4)) & 15) << 12) >> shift;
        s += (v->p1 * adpcm_f[filt][0] + v->p2 * adpcm_f[filt][1] + 32) >> 6;
        if (s > 32767) s = 32767; if (s < -32768) s = -32768;
        v->p2 = v->p1; v->p1 = (s16)s;
        v->dec[i] = (s16)s;
    }
    v->pos = 0;
}

static void key_on(core_t *c, int n) {
    voice_t *v = &c->v[n];
    v->nax = v->ssa; v->p1 = v->p2 = v->h0 = v->h1 = 0; v->counter = 0;
    v->phase = ENV_A; v->env = 0; v->env_wait = 0;
    c->endx &= ~(1u << n);
    decode_block(v);
    n_kon++;
}

/* one sample further into the voice; block flags act when a block is used up */
static void next_sample(core_t *c, int n) {
    voice_t *v = &c->v[n];
    v->h1 = v->h0; v->h0 = v->dec[v->pos];
    if (++v->pos < 28) return;
    if (v->flags & 1) {
        c->endx |= 1u << n;
        if (v->flags & 2) v->nax = v->lsa;
        else { v->phase = ENV_OFF; v->env = 0; v->nax += 8; }
    } else v->nax += 8;
    v->nax &= 0xfffff;
    decode_block(v);
}

/* PS1/PS2 SPU envelope: rate = 7 bits, shift = rate >> 2, step from rate & 3 */
static void env_tick(voice_t *v) {
    int rate, ex, dec;
    switch (v->phase) {
    case ENV_A: rate = (v->adsr1 >> 8) & 0x7f; ex = v->adsr1 >> 15; dec = 0; break;
    case ENV_D: rate = ((v->adsr1 >> 4) & 15) << 2; ex = 1; dec = 1; break;
    case ENV_S: rate = (v->adsr2 >> 6) & 0x7f; ex = v->adsr2 >> 15; dec = (v->adsr2 >> 14) & 1; break;
    case ENV_R: rate = (v->adsr2 & 31) << 2; ex = (v->adsr2 >> 5) & 1; dec = 1; break;
    default: return;
    }
    if (--v->env_wait > 0) return;
    int shift = rate >> 2, step = dec ? -8 + (rate & 3) : 7 - (rate & 3);
    s32 cycles = 1 << (shift > 11 ? shift - 11 : 0);
    s32 stepv = step << (shift < 11 ? 11 - shift : 0);
    if (ex && !dec && v->env > 0x6000) cycles *= 4;
    if (ex && dec) stepv = (s32)((s64)stepv * v->env >> 15);
    v->env_wait = cycles;
    v->env += stepv;
    if (v->env > 0x7fff) v->env = 0x7fff;
    if (v->env < 0) v->env = 0;
    switch (v->phase) {
    case ENV_A: if (v->env >= 0x7fff) v->phase = ENV_D; break;
    case ENV_D: if (v->env <= (((v->adsr1 & 15) + 1) << 11)) v->phase = ENV_S; break;
    case ENV_R: if (v->env <= 0) v->phase = ENV_OFF; break;
    }
}

static s32 vol15(u16 r) {             /* fixed volume: 15-bit signed in bits 0-14 */
    if (r & 0x8000) { n_sweep_vol++; return 0x7fff; }
    return (s32)(s16)(r << 1);
}

static void mix_voices(s32 *outl, s32 *outr) {
    for (int ci = 0; ci < 2; ci++) {
        core_t *c = &core[ci];
        s32 l = 0, r = 0;
        for (int n = 0; n < 24; n++) {
            voice_t *v = &c->v[n];
            if (v->phase == ENV_OFF) continue;
            u32 p = v->pitch > 0x3fff ? 0x3fff : v->pitch;
            v->counter += p;
            while (v->counter >= 0x1000) { v->counter -= 0x1000; next_sample(c, n); }
            s32 s = v->h1 + (((v->h0 - v->h1) * (s32)v->counter) >> 12);
            env_tick(v);
            s = (s * v->env) >> 15;
            if (c->vmixl & (1u << n)) l += (s * vol15(v->voll)) >> 15;
            if (c->vmixr & (1u << n)) r += (s * vol15(v->volr)) >> 15;
        }
        { s32 a = l < 0 ? -l : l, b = r < 0 ? -r : r; if (a > core_peak[ci]) core_peak[ci] = a; if (b > core_peak[ci]) core_peak[ci] = b;
          /* SPU_PEAK_DUMP=<level>: list the voices the first 3 times a core sum passes it */
          static int lim = -1, dumps; if (lim < 0) { const char *e = getenv("SPU_PEAK_DUMP"); lim = e ? atoi(e) : 0; }
          if (lim && dumps < 3 && (a > lim || b > lim)) {
              dumps++; LOG("spu2: core%d sum %d/%d at frame %llu:\n", ci, l, r, (unsigned long long)g_frame);
              for (int n = 0; n < 24; n++) { voice_t *v = &c->v[n]; if (v->phase == ENV_OFF) continue;
                  LOG("  v%02d ph%d env %04x vol %04x/%04x pitch %04x ssa %05x nax %05x adsr %04x/%04x s %d\n", n, v->phase, v->env,
                      v->voll, v->volr, v->pitch, v->ssa, v->nax, v->adsr1, v->adsr2, v->h0); }
          } }
        /* 64-bit: a loud core sum (93064 seen at a stage start) times a volume near
           0x7ffe passes 2^31; the 32-bit product wrapped and flipped single samples
           by 131072 after the shift: the crackle at the start of every stage */
        *outl += (s32)(((s64)l * vol15(c->mvoll)) >> 15);
        *outr += (s32)(((s64)r * vol15(c->mvolr)) >> 15);
    }
}

/* ---- libsd entry points (entry: core bit 0, voice bits 1-5, register bits 8-15) ---- */
void spu2_set_param(u32 entry, u32 val) {
    spu2_update();
    core_t *c = &core[entry & 1]; voice_t *v = &c->v[((entry >> 1) & 31) % 24];
    switch ((entry >> 8) & 0xff) {
    case 0x00: v->voll = (u16)val; break;
    case 0x01: v->volr = (u16)val; break;
    case 0x02: v->pitch = (u16)val; break;
    case 0x03: v->adsr1 = (u16)val; break;
    case 0x04: v->adsr2 = (u16)val; break;
    case 0x09: c->mvoll = (u16)val; break;
    case 0x0a: c->mvolr = (u16)val; break;
    case 0x0f: c->bvoll = (u16)val; break;   /* BVOLL/R: the EE sets these over SDRDRV around movies */
    case 0x10: c->bvolr = (u16)val; break;
    default: break;                  /* effect/aux volumes etc. */
    }
    if (g_log_spu > 1) LOG("spu2: param %04x = %04x at %llu\n", entry, val, (unsigned long long)ee.cycles);
}
u32 spu2_get_param(u32 entry) {
    spu2_update();
    core_t *c = &core[entry & 1]; voice_t *v = &c->v[((entry >> 1) & 31) % 24];
    switch ((entry >> 8) & 0xff) {
    case 0x00: return v->voll; case 0x01: return v->volr; case 0x02: return v->pitch;
    case 0x03: return v->adsr1; case 0x04: return v->adsr2;
    case 0x05: return (u32)v->env;                        /* ENVX */
    case 0x06: return (u32)(v->env * vol15(v->voll) >> 15) & 0xffff;
    case 0x07: return (u32)(v->env * vol15(v->volr) >> 15) & 0xffff;
    case 0x09: return c->mvoll; case 0x0a: return c->mvolr;
    case 0x0f: return c->bvoll; case 0x10: return c->bvolr;
    }
    return 0;
}
void spu2_set_switch(u32 entry, u32 val) {
    spu2_update();
    core_t *c = &core[entry & 1]; val &= 0xffffff;
    switch ((entry >> 8) & 0xff) {
    case 0x13: c->pmon = val; break;
    case 0x14: c->non = val; break;
    case 0x15: for (int n = 0; n < 24; n++) if (val & (1u << n)) key_on(c, n); break;
    case 0x16: for (int n = 0; n < 24; n++) if ((val & (1u << n)) && c->v[n].phase != ENV_OFF) { c->v[n].phase = ENV_R; c->v[n].env_wait = 0; } break;
    case 0x17: c->endx = val; break;
    case 0x18: c->vmixl = val; break;
    case 0x19: c->vmixel = val; break;
    case 0x1a: c->vmixr = val; break;
    case 0x1b: c->vmixer = val; break;
    }
    if (g_log_spu) LOG("spu2: switch %04x = %06x at %llu\n", entry, val, (unsigned long long)ee.cycles);
}
u32 spu2_get_switch(u32 entry) {
    spu2_update();
    core_t *c = &core[entry & 1];
    switch ((entry >> 8) & 0xff) {
    case 0x13: return c->pmon; case 0x14: return c->non;
    case 0x17: return c->endx;
    case 0x18: return c->vmixl; case 0x19: return c->vmixel; case 0x1a: return c->vmixr; case 0x1b: return c->vmixer;
    }
    return 0;
}
/* byte addresses */
void spu2_set_addr(u32 entry, u32 addr) {
    spu2_update();
    core_t *c = &core[entry & 1]; voice_t *v = &c->v[((entry >> 1) & 31) % 24];
    u32 h = (addr >> 1) & 0xfffff;
    switch ((entry >> 8) & 0xff) {
    case 0x20: v->ssa = h; break;
    case 0x21: v->lsa = h; v->lsa_written = 1; break;
    case 0x22: v->nax = h; break;
    default: break;                  /* ESA/EEA/TSA/IRQA */
    }
    if (g_log_spu > 1) LOG("spu2: addr %04x = %06x\n", entry, addr);
}
u32 spu2_get_addr(u32 entry) {
    spu2_update();
    core_t *c = &core[entry & 1]; voice_t *v = &c->v[((entry >> 1) & 31) % 24];
    switch ((entry >> 8) & 0xff) {
    case 0x20: return v->ssa << 1; case 0x21: return v->lsa << 1; case 0x22: return v->nax << 1;
    }
    return 0;
}
void spu2_core_attr(u32 entry, u32 val) { spu2_update(); core[entry & 1].attr = (u16)val; }
/* IOP RAM -> sound RAM (write) or back (read), done at once */
u32 spu2_voice_trans(int ch, int mode, u32 iop_addr, u32 spu_addr, u32 size) {
    spu2_update();
    u32 h = (spu_addr >> 1) & 0xfffff;
    for (u32 k = 0; k + 1 < size; k += 2) {
        u16 *p = &sram[(h + k / 2) & 0xfffff];
        if (mode & 1) memcpy(iop_ram + ((iop_addr + k) & 0x1ffffe), p, 2);
        else memcpy(p, iop_ram + ((iop_addr + k) & 0x1ffffe), 2);
    }
    if (g_log_spu) LOG("spu2: voice trans ch%d mode %x iop %08x -> spu %06x size %x\n", ch, mode, iop_addr, spu_addr, size);
    return size;
}
void spu2_reset(void) {
    spu2_update();
    memset(core, 0, sizeof core);
    for (int c = 0; c < 2; c++) {
        for (int n = 0; n < 24; n++) core[c].v[n].phase = ENV_OFF;
        /* sceSdInit leaves every voice in the dry mix */
        core[c].vmixl = core[c].vmixr = 0xffffff;
        core[c].endx = 0xffffff;   /* all voices start ended (as PCSX2's core init). Tenchu's K2SoundDriver reports ENDX
                                      to the game as "voice done"; 0 kept the Loading screen waiting forever */
    }
}

static void mix_frame(s32 *l, s32 *r) {
    mix_voices(l, r);
    for (int c = 0; c < 2; c++) {
        bt_t *b = &bt[c];
        if (!b->on || mixed < b->start) continue;
        u64 f = mixed - b->start;
        {   /* SPU_STREAM_CHECK=1 (debug): a half about to play again unchanged = the game had not refilled it */
            static int chk = -1; if (chk < 0) { const char *e = getenv("SPU_STREAM_CHECK"); chk = e && *e == '1'; }
            u32 halfb = b->size / 2;
            if (chk && halfb && (f * 4) % halfb == 0) {
                static u64 hsh[2][2], nstale, nhalves; static u32 lastgen[2];
                u32 h = (u32)(((f * 4) % b->size) / halfb) & 1;
                if (lastgen[c] != b->gen) { lastgen[c] = b->gen; hsh[c][0] = hsh[c][1] = 0; }
                u64 x = 1469598103934665603ull;
                for (u32 k = 0; k < halfb; k += 2) { x ^= (u16)iop16(b->addr + h * halfb + k); x *= 1099511628211ull; }
                nhalves++;
                if (hsh[c][h] == x) {
                    nstale++;
                    if (nstale <= 30) {
                        extern u64 g_bt_irq_cyc[2], g_bt_irq_n[2];
                        u64 at = start_cyc + (mixed * 294912000ull) / RATE;   /* when this frame plays, in EE cycles */
                        LOG("spu2: stream ch%d half %u replayed unchanged at frame %llu (stream frame %llu; %llu of %llu halves); "
                            "mixed %lld cyc late, last half irq %lld cyc before it (#%llu), half = %llu cyc\n",
                            c, h, (unsigned long long)g_frame, (unsigned long long)f, (unsigned long long)nstale, (unsigned long long)nhalves,
                            (long long)(ee.cycles - at), (long long)(at - g_bt_irq_cyc[c]), (unsigned long long)g_bt_irq_n[c],
                            (unsigned long long)((u64)halfb / 4 * 294912000ull / RATE));
                        extern u64 g_sq_cyc[8], g_sq_f[8]; extern u32 g_sq_n;
                        for (u32 j = g_sq_n > 6 ? g_sq_n - 6 : 0; j < g_sq_n; j++)
                            LOG("  status query: %lld cyc before this frame's play time, stream frame %llu (half %llu)\n",
                                (long long)(at - g_sq_cyc[j & 7]), (unsigned long long)g_sq_f[j & 7], (unsigned long long)((g_sq_f[j & 7] * 4 % b->size) / halfb));
                    }
                }
                hsh[c][h] = x;
            }
        }
        u32 bytes = (u32)((f * 4) % b->size);           /* position in the stereo stream */
        u32 blk = bytes / 1024, in = (bytes % 1024) / 2; /* 1024 bytes = 256 frames: 512 L + 512 R */
        u32 base = b->addr + blk * 1024 + (in / 2) * 2;
        *l += (iop16(base) * (s32)(s16)core[c].bvoll) >> 15;      /* BVOL: plain 16-bit signed, no sweep bits */
        *r += (iop16(base + 512) * (s32)(s16)core[c].bvolr) >> 15;
    }
}

int g_spu_volume = -1;
static void spu2_volume_init(void) {
    const char *e = getenv("SPU_VOLUME"); int v = e ? atoi(e) : 100;
    g_spu_volume = v < 0 ? 0 : v > 100 ? 100 : v;
}

/* mix up to the current emulated time */
void spu2_update(void) {
    if (!started) { started = 1; start_cyc = ee.cycles; }
    u64 target = (ee.cycles - start_cyc) * RATE / 294912000ull;
    if (target - mixed > RATE) mixed = target - RATE;   /* a long stall: skip, do not mix a second of catch-up */
    while (mixed < target) {
        s32 l = 0, r = 0;
        mix_frame(&l, &r);
        {   /* SPU_VOLUME=<percent> (default 100, wrc.ini volume): output volume, e.g. 50 for
               test runs; the in-game menu (menu.c) changes g_spu_volume */
            if (g_spu_volume < 0) spu2_volume_init();
            int vol = g_spu_volume;
            if (vol != 100) { l = l * vol / 100; r = r * vol / 100; }
        }
        if (l > 32767 || l < -32768 || r > 32767 || r < -32768) n_clip++;
        if (l > 32767) l = 32767; if (l < -32768) l = -32768;
        if (r > 32767) r = 32767; if (r < -32768) r = -32768;
        u32 fr = (u16)l | ((u32)(u16)r << 16);
        u32 w = wr;
        if (w - rd < RING) { ring[w & (RING - 1)] = fr; wr = w + 1; }
        if (wav) { fwrite(&fr, 4, 1, wav); wav_frames++; }
        mixed++; n_spu_frames++;
    }
}

/* SPU_WAV=<file>: everything mixed, in emulated time (works in --turbo) */
static void wav_header(void) {
    u32 data = wav_frames * 4;
    u8 h[44] = "RIFF"; u32 v;
    v = 36 + data; memcpy(h + 4, &v, 4); memcpy(h + 8, "WAVEfmt ", 8);
    v = 16; memcpy(h + 16, &v, 4);
    u16 s = 1; memcpy(h + 20, &s, 2); s = 2; memcpy(h + 22, &s, 2);
    v = RATE; memcpy(h + 24, &v, 4); v = RATE * 4; memcpy(h + 28, &v, 4);
    s = 4; memcpy(h + 32, &s, 2); s = 16; memcpy(h + 34, &s, 2);
    memcpy(h + 36, "data", 4); memcpy(h + 40, &data, 4);
    fseek(wav, 0, SEEK_SET); fwrite(h, 1, 44, wav); fseek(wav, 0, SEEK_END);
}
static void wav_close(void) { if (wav) { wav_header(); fclose(wav); wav = 0; } }

/* ---- host output: waveOut, a thread refills buffers as they finish -------------- */
/* two outputs with their own buffers: a new one is complete before the old one is let go */
typedef struct { HWAVEOUT h; WAVEHDR hdr[NWBUF]; u32 buf[NWBUF][WBUF]; int stuck; } wave_out;
static wave_out outs[2], *volatile out;   /* out: the one playing, NULL = none */
static HANDLE wev;

/* Buffers carry whatever is ready (256..WBUF frames). Silence is queued only
 * when fewer than two buffers are still playing, i.e. the device would
 * really run dry; otherwise the thread waits for the emulator to mix more.
 * Cushion: playback starts (and restarts after running dry) only once PRIME
 * frames (64 ms) are ready, so frames up to ~25 ms late (a busy PC) are
 * absorbed instead of each one being a crackle; running dry while playing
 * counts as one underrun, and the rebuild is one short gap. */
#define MINF 256
static FILE *out_raw;
#define PRIME (3 * WBUF)
/* Open the sound output: the default one, from the third try on any other that takes it (sound in the wrong place
 * beats none), and back to the default one once it opens. A refusal is logged with Windows' reason (issue 3: no
 * sound, no reason in the log). */
static int out_other;   /* playing on another output than the default one */
static void out_close(wave_out *o) {
    MMRESULT r = 0;
    waveOutReset(o->h);   /* fails on a device that is gone; whether the buffers are free, unprepare tells */
    for (int k = 0; k < NWBUF; k++)
        if (o->hdr[k].dwFlags & WHDR_PREPARED) { MMRESULT u = waveOutUnprepareHeader(o->h, &o->hdr[k], sizeof o->hdr[k]); if (u) r = u; }
    if (!r) r = waveOutClose(o->h);
    if (r) { o->stuck = 1; LOG("spu2: an audio output did not close (error %u); its buffers stay with it\n", r); }
}
static MMRESULT out_open(wave_out *o, UINT id) {
    WAVEFORMATEX f = { WAVE_FORMAT_PCM, 2, RATE, RATE * 4, 4, 16, 0 };
    MMRESULT e = waveOutOpen(&o->h, id, &f, (DWORD_PTR)wev, 0, CALLBACK_EVENT);
    if (e) return e;
    memset(o->hdr, 0, sizeof o->hdr);
    for (int k = 0; k < NWBUF; k++) {
        o->hdr[k].lpData = (LPSTR)o->buf[k]; o->hdr[k].dwBufferLength = WBUF * 4;
        e = waveOutPrepareHeader(o->h, &o->hdr[k], sizeof o->hdr[k]);
        if (e) { out_close(o); return e; }
        o->hdr[k].dwFlags |= WHDR_DONE;
    }
    /* 5 ms of silence: an output that opens but takes no sound is no output */
    memset(o->buf[0], 0, MINF * 4); o->hdr[0].dwBufferLength = MINF * 4;
    o->hdr[0].dwFlags &= ~WHDR_DONE;
    e = waveOutWrite(o->h, &o->hdr[0], sizeof o->hdr[0]);
    if (e) out_close(o);
    return e;
}
static int wave_open(void) {
    static unsigned tries; static MMRESULT last;
    wave_out *old = out, *o = old == &outs[0] ? &outs[1] : &outs[0];
    if (o->stuck && !old) o = &outs[1];
    if (o->stuck) return 0;
    UINT n = waveOutGetNumDevs(); int dev = -1;
    MMRESULT e = out_open(o, WAVE_MAPPER);
    if (tries++ == 0 && e) {
        LOG("spu2: %u sound outputs\n", n);
        for (UINT i = 0; i < n; i++) { WAVEOUTCAPSA c; if (!waveOutGetDevCapsA(i, &c, sizeof c)) LOG("spu2:   %u \"%s\"\n", i, c.szPname); }
    }
    if (e && e != last) {
        char t[MAXERRORLENGTH] = ""; waveOutGetErrorTextA(e, t, sizeof t);
        LOG("spu2: cannot open audio output: error %u (%s); trying again\n", e, t);
    }
    last = e;
    for (UINT i = 0; !old && e && !o->stuck && tries > 2 && i < n; i++) if (!(e = out_open(o, i))) dev = (int)i;
    if (e) return 0;
    out = o; out_other = dev >= 0;
    if (old) out_close(old);
    LOG("spu2: audio out 48 kHz stereo (waveOut, %d x %d frames)\n", NWBUF, WBUF);
    if (tries > 1) LOG("spu2: opened at try %u, output %d (-1 = Windows' choice)\n", tries, dev);
    return 1;
}
static DWORD WINAPI audio_thread(void *p) {
    (void)p;
    int primed = 0;
    u32 frac = 0;   /* resampler phase between ring frames, 16.16 */
    s32 low = 0;    /* the reserve against its target, averaged */
    DWORD tried = GetTickCount(); int failed = 0;   /* writes the output refused in a row */
    for (;;) {
        WaitForSingleObject(wev, 5);
        /* no output yet: try every 2 s. On another output than the default one: every 10 s (shortcut: a slow refusal can
           cause a short gap there; a thread of its own if it is heard) */
        if ((!out || out_other) && GetTickCount() - tried >= (out ? 10000u : 2000u)) {
            int silent = !out;
            if (wave_open()) {
                primed = 0; low = 0;
                if (silent) { extern void audio_diag(int); audio_diag(0); rd = wr; }   /* from now on, not what was mixed meanwhile */
            }
            tried = GetTickCount();
        }
        if (!out) continue;
        HWAVEOUT wo = out->h; WAVEHDR *hdr = out->hdr; u32 (*wbuf)[WBUF] = out->buf;
        int pending = 0; u32 queued = 0;
        for (int k = 0; k < NWBUF; k++) if (!(hdr[k].dwFlags & WHDR_DONE)) { pending++; queued += hdr[k].dwBufferLength / 4; }
        for (int k = 0; k < NWBUF; k++) {
            if (!(hdr[k].dwFlags & WHDR_DONE)) continue;
            u32 avail = wr - rd;
            if (!primed && avail >= PRIME) primed = 1;
            u32 n = !primed ? 0 : avail < WBUF ? avail : WBUF;
            if (n < MINF) {
                if (pending >= 2) break;                       /* still playing: wait for more */
                memset(wbuf[k], 0, MINF * 4); n = 0;           /* about to run dry: a little silence */
                hdr[k].dwBufferLength = MINF * 4;
                extern volatile int g_menu_open;
                if (primed && g_frame > 120 && !g_menu_open) { n_spu_underruns++; if (n_spu_underruns <= 60) LOG("spu2: underrun at frame %llu\n", (unsigned long long)g_frame); }
                primed = 0; frac = 0; low = 0;
            } else {
                /* With vsync pacing the game runs at the display's 60.00 Hz instead
                 * of 59.94, so it mixes ~48048 frames a second for a 48000 device.
                 * The backlog is held near PRIME + WBUF by playing the ring slightly
                 * fast or slow (linear interpolation, +0.3% / -0.1% as a rule: a pitch
                 * change far below hearing). Skipping whole frames clicked (Codex). */
                s32 err = (s32)(queued + avail) - (s32)(PRIME + WBUF);
                s32 adj = err / 16; if (adj > 200) adj = 200; if (adj < -64) adj = -64;
                /* on average below the 64 ms it starts with: up to 1% slower. A 60 Hz monitor that misses a refresh costs
                 * 16.7 ms the game cannot catch up; 0.1% took 8 s or more to win that back, and the misses added up
                 * (issue 3). The average (~0.3 s): the count jumps by a whole buffer, and notes would waver with it. */
                low += (err - low) / 16;
                if (low < -WBUF) { adj += low + WBUF; if (adj < -655) adj = -655; }
                u32 step = 65536 + adj;
                u32 r0 = rd, pos = frac, i = 0;
                /* pos >> 16 + 1 must stay below avail: never read past wr (reading
                 * past it once made the ring look full forever, only zeros played) */
                for (; i < n && (pos >> 16) + 1 < avail; i++, pos += step) {
                    u32 a = ring[(r0 + (pos >> 16)) & (RING - 1)], b = ring[(r0 + (pos >> 16) + 1) & (RING - 1)];
                    s64 f = pos & 0xffff;   /* 64-bit products: no reliance on -fwrapv */
                    s32 l = (s16)a + (s32)((((s64)(s16)b - (s16)a) * f) >> 16);
                    s32 r = (s16)(a >> 16) + (s32)((((s64)(s16)(b >> 16) - (s16)(a >> 16)) * f) >> 16);
                    wbuf[k][i] = (u16)l | (u32)(u16)r << 16;
                }
                n = i; queued += n;
                rd = r0 + (pos >> 16); frac = pos & 0xffff;
                { static s64 net; net += (s64)(pos >> 16) - (s64)n;   /* source frames used minus frames played */
                  if (net > 0) { n_spu_dropped += (u64)net; net = 0; } }
                hdr[k].dwBufferLength = n * 4;
            }
            if (out_raw) fwrite(wbuf[k], 1, hdr[k].dwBufferLength, out_raw);   /* SPU_OUT_RAW: exactly what the device gets */
            hdr[k].dwFlags &= ~WHDR_DONE;
            MMRESULT wr_res = waveOutWrite(wo, &hdr[k], sizeof hdr[k]);
            if (wr_res != MMSYSERR_NOERROR) {   /* the device did not take it: keep the slot usable (that audio is lost) */
                static int nerr; if (nerr++ < 5) LOG("spu2: waveOutWrite failed %u\n", wr_res);
                hdr[k].dwFlags |= WHDR_DONE; failed++;
                continue;
            }
            pending++; failed = 0;
        }
        if (failed >= NWBUF) {   /* the output is gone (unplugged): let it go and look for one again */
            wave_out *o = out; out = NULL; out_other = 0; failed = 0;
            LOG("spu2: the audio output takes no more sound; looking for another\n");
            out_close(o); tried = GetTickCount();
        }
    }
    return 0;
}

void spu2_init(void) {
    const char *w = getenv("SPU_WAV");
    if (w && (wav = fopen(w, "wb"))) { u8 z[44] = { 0 }; fwrite(z, 1, 44, wav); atexit(wav_close); LOG("spu2: writing %s\n", w); }
    if (g_no_audio || g_turbo) { LOG("spu2: no audio output (%s)\n", g_turbo ? "--turbo" : "--no-audio"); return; }
    { const char *o = getenv("SPU_OUT_RAW"); if (o) out_raw = fopen(o, "wb"); }
    wev = CreateEventA(NULL, FALSE, FALSE, NULL);
    wave_open();   /* refused: the thread goes on trying */
    /* time-critical: a busy PC (builds, other games) must not starve the refills */
    HANDLE th = CreateThread(NULL, 0, audio_thread, NULL, 0, NULL);
    if (th) SetThreadPriority(th, THREAD_PRIORITY_TIME_CRITICAL);
    SetEvent(wev);
    atexit(spu2_stats);   /* also on a window close or the menu's exit, not only at --frames */
    if (out) { extern void audio_diag(int); audio_diag(0); }
}

void spu2_stats(void) {
    static int done; if (done++) return;
    wave_out *o = out;
    if (o) { MMTIME t = { TIME_SAMPLES }; if (waveOutGetPosition(o->h, &t, sizeof t) == MMSYSERR_NOERROR) LOG("spu2: device played %lu frames\n", (unsigned long)t.u.sample); extern void audio_diag(int); audio_diag(0); }
    LOG("spu2: %llu key-ons, %llu volume reads in sweep mode (not modelled)\n", (unsigned long long)n_kon, (unsigned long long)n_sweep_vol);
    { extern u64 g_adpcm_bad, g_adpcm_blocks; LOG("spu2: %llu ADPCM blocks decoded, %llu with an invalid header (shift > 12 or filter > 4)\n", (unsigned long long)g_adpcm_blocks, (unsigned long long)g_adpcm_bad); }
    LOG("spu2: %llu frames mixed, %llu output underruns, %llu frames played away for drift (resampled)\n", (unsigned long long)n_spu_frames,
        (unsigned long long)n_spu_underruns, (unsigned long long)n_spu_dropped);
    LOG("spu2: voice sum peak core0 %d, core1 %d (32767 = full scale); %llu frames clipped at the output\n",
        core_peak[0], core_peak[1], (unsigned long long)n_clip);
}
u64 g_bt_irq_cyc[2], g_bt_irq_n[2];   /* iop.c: when the block-transfer half handler last ran (SPU_STREAM_CHECK) */
u64 g_sq_cyc[8], g_sq_f[8]; u32 g_sq_n;   /* the last BlockTransStatus queries (SPU_STREAM_CHECK) */
u64 g_adpcm_bad, g_adpcm_blocks;   /* decode_block: blocks with a header the hardware would not produce */
