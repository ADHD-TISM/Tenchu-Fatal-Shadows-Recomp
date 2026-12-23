/* EE memory map and hardware registers: timers, DMAC, INTC, GS privileged
 * registers, SIF registers. Unknown registers are kept in a sparse store so
 * reads give back what was written. */
#include "rt.h"
#include <stdlib.h>

u8 *ee_page[1 << 20];
u8 ee_ram[32 << 20] __attribute__((aligned(64)));
u8 ee_spr[16 << 10] __attribute__((aligned(64)));
u8 vu0_mem[0x1000], vu0_code[0x1000], vu1_mem[0x4000], vu1_code[0x4000];

u32 intc_stat, intc_mask;
u32 dmac_stat, dmac_ctrl, dmac_pcr;
u32 gs_csr = 0x551b0000, gs_imr = 0x7f00;
u64 gs_priv[0x20];

static u32 io_store[0x10000 / 4];      /* 0x10000000 - 0x1000ffff */
static u32 dma_regs[10][0x10];         /* per channel, 0x10 stride */
static const u32 dma_base[10] = { 0x8000, 0x9000, 0xa000, 0xb000, 0xb400, 0xc000, 0xc400, 0xc800, 0xd000, 0xd400 };
static u32 tim_mode[4], tim_comp[4], tim_hold[4];
static u64 tim_base[4];

u32 *hw_dma_regs(int ch) { return dma_regs[ch]; }

static void map(u32 va, u8 *host, u32 size) {
    for (u32 o = 0; o < size; o += 0x1000) ee_page[(va + o) >> 12] = host + o;
}

void hw_init(void) {
    static const u32 ram_alias[] = { 0x00000000, 0x20000000, 0x30000000, 0x80000000, 0xa0000000 };
    for (unsigned k = 0; k < sizeof ram_alias / 4; k++) map(ram_alias[k], ee_ram, 32 << 20);
    map(0x70000000, ee_spr, 16 << 10);
    map(0x11000000, vu0_code, 0x1000);
    map(0x11004000, vu0_mem, 0x1000);
    map(0x11008000, vu1_code, 0x4000);
    map(0x1100c000, vu1_mem, 0x4000);
}

/* ---- interrupts ------------------------------------------------------- */
/* INTC_STAT as the game reads it: the kernel acknowledges a bit when it runs the handlers, but
   Tenchu waits for vblank (fn 10ff30) by clearing VBON and polling INTC_STAT while its own VBON
   handler is installed. intc_seen keeps every bit raised since the game last cleared it. */
static u32 intc_seen;
void intc_raise(int bit) {
    intc_stat |= 1u << bit; intc_seen |= 1u << bit;
    if (intc_mask & (1u << bit)) kernel_run_intc_handlers(bit);
}

void dmac_raise(int ch) {
    dmac_stat |= 1u << ch;
    if (dmac_stat & (1u << (16 + ch))) kernel_run_dmac_handlers(ch);
}

/* ---- DMA ---------------------------------------------------------------- */
static u8 *dma_ptr(u32 a, int spr) {
    if (spr || (a & 0x80000000u)) return ee_spr + (a & 0x3ff0);
    return ee_ram + (a & 0x01fffff0);
}

/* ---- PATH3 masking (VIF1 MSKPATH3) ---------------------------------------------------------
 * Tenchu streams each object's texture through PATH3 (GIF DMA ch2) into two buffers (0x3300 /
 * 0x3480). Its VIF1 list does, per object: DIRECT (TEX0 for this object), MSKPATH3 0 then
 * MSKPATH3 1 (one PATH3 packet, this object's texture + CLUT, goes through), then the VU1 draw.
 * It kicks ch2 just after ch1; on the console VIF1 is still near the start then. Here ch1 runs
 * at once, so every texture came after every draw (speckled ground). Now:
 * - ch2 goes packet by packet (GIF tags, EOP) and stops at a packet boundary while masked;
 * - MSKPATH3 0 lets exactly one waiting packet through;
 * - if ch2 has not started yet, VIF1 waits at the MSKPATH3 0 (p3_wait) until it does. A vblank
 *   or the game polling D1_CHCR lets VIF1 go on without it (no deadlock if no texture comes).
 * PATH3 starts unmasked: a game that never masks sends whole chains as before. */
const char *g_vif_entry;   /* debug: what started the current VIF1 work */
static int p3_unmasked = 1, p3_budget, p3_wait, p3_inpkt, p3_eop, p3_force, p3_kicked;
static u32 p3_left;
u64 n_p3_pulses, n_p3_waits, n_p3_timeouts;
void gif_dma(const u8 *p, u32 nqw, int path);
static u32 path3_send(const u8 *p, u32 nqw) {
    u32 k = 0;
    while (k < nqw) {
        if (!p3_left) {                        /* this quadword is a GIF tag */
            if (!p3_inpkt) {
                /* masked: stop between packets. Only while VIF1 runs its list: once VIF1 is idle nothing
                   would unmask, and Tenchu's menus send PATH3 with the mask left on (it hung there) */
                if (!p3_unmasked && !p3_budget && !p3_force) break;
                p3_inpkt = 1;
            }
            u64 tag; memcpy(&tag, p + 16 * k, 8);
            u32 nloop = tag & 0x7fff, flg = (tag >> 58) & 3, nreg = (tag >> 60) & 15;
            if (!nreg) nreg = 16;
            p3_eop = (tag >> 15) & 1;
            p3_left = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
            { extern int g_log_vif; if (g_log_vif) LOG("p3: tag nloop %u flg %u nreg %u eop %u regs %08x%08x budget %d mask %d\n", nloop, flg, nreg, p3_eop,
                  (u32)(*(const u64 *)(p + 16 * k + 8) >> 32), (u32)*(const u64 *)(p + 16 * k + 8), p3_budget, !p3_unmasked); }
            k++;
        } else {
            u32 take = nqw - k < p3_left ? nqw - k : p3_left;
            k += take; p3_left -= take;
        }
        if (!p3_left && p3_eop) { p3_inpkt = 0; p3_eop = 0; if (p3_budget) p3_budget--; }
    }
    if (k) gif_dma(p, k, 3);
    return k;
}
static void dma_continue(int ch);
static int ch2_pending(void) { return (dma_regs[2][0] & 0x100) && (dmac_ctrl & 1); }
/* one packet now, with PATH3 masked around it (the game masks again right after) */
static void path3_one_packet(void) {
    int was = p3_unmasked; p3_unmasked = 0; p3_budget = 1;
    dma_continue(2);
    p3_budget = 0; p3_unmasked = was;
    n_p3_pulses++;
}
/* VIF1 (the unit the EE sees) met MSKPATH3; returns 1 if it must wait for PATH3 */
int path3_vif_mask(int masked) {
    { extern int g_log_vif; if (g_log_vif) LOG("p3: MSKPATH3 %d, ch2 %s\n", masked, ch2_pending() ? "waiting" : "idle"); }
    if (masked) { p3_unmasked = 0; return 0; }
    /* the mask is a level: a second MSKPATH3 0 with no MSKPATH3 1 between lets nothing more through.
       Tenchu's list unmasks twice in a row near its start; counting both put every later texture two
       objects early, so the water surface drew with the next object's texture (coloured blobs) */
    if (p3_unmasked && ch2_pending()) return 0;   /* a chain not kicked yet still gets its rendezvous below (Codex) */
    p3_unmasked = 1;

    if (ch2_pending()) {
        /* graphics thread on: the EE's VIF1 scan queues its data when it returns, so the packet would go
           ahead of the VIF1 data before this pulse (the previous object's draw): the ground came out
           speckled with threads on, right with GS_THREAD=0. Queue that data first. */
        void vif1_scan_flush(void); vif1_scan_flush();
        path3_one_packet(); return 0;
    }
    /* nothing waiting. Wait only for a PATH3 chain this VIF1 list has not had yet: Tenchu kicks ch2
       right after ch1 (fn 134b10), and the first pulse comes before that here. Pulses after the
       chain is used up pass, as on the console (waiting there held the world back by frames) */
    if (p3_kicked) return 0;
    p3_wait = 1; n_p3_waits++;
    return 1;
}
void vif1_path3_release(void);   /* vif.c: let a VIF1 that waits for PATH3 go on */

/* PATH3 held by the mask while VIF1 is idle: nothing will unmask it (Tenchu sends PATH3 alone in its
   menus with the mask left on from the last list), so it all goes. Called when VIF1 finishes and when
   the game spins on D2_CHCR. */
u64 n_p3_flushes;
static void path3_flush_if_idle(void) {
    if (!ch2_pending() || (dma_regs[1][0] & 0x100) || p3_force) return;
    p3_force = 1; dma_continue(2); p3_force = 0; n_p3_flushes++;
}
void path3_timeout(void) {   /* vblank: only a VIF1 waiting for PATH3 is let go. Held PATH3 is NOT sent here:
                                Tenchu kicks ch2 early in the frame and VIF1 much later, often after a vblank;
                                sending PATH3 then put Rin and the HUD a frame before the world */
    if (!p3_wait) return;
    p3_wait = 0; n_p3_timeouts++;
    vif1_path3_release();
}

/* Hand nqw quadwords to the channel's device; returns how many it took (a
 * VIF stops early when an i-bit command raised its interrupt). */
static u32 dma_send(int ch, const u8 *p, u32 nqw) {
    if (!nqw) return 0;
    switch (ch) {
    case 0: return vif0_transfer(p, nqw);
    case 1: return vif1_transfer(p, nqw);
    case 2: return path3_send(p, nqw);
    case 9: {
        u32 sadr = dma_regs[9][8] & 0x3ff0;
        for (u32 k = 0; k < nqw; k++) { memcpy(ee_spr + sadr, p + 16 * k, 16); sadr = (sadr + 16) & 0x3ff0; }
        dma_regs[9][8] = sadr;
        return nqw; }
    default:
        if (g_log_io) LOG("dma: ch%d send %u qw ignored\n", ch, nqw);
        return nqw;
    }
}

/* State lives in MADR/QWC/TADR/ASR like on the DMAC, so a channel whose
 * device stalls (VIF interrupt) stops with STR still set and continues from
 * dma_resume(). dma_tag_end marks "last tag read, finish QWC and stop". */
static int dma_tag_end[10];

/* interleave mode (scratchpad channels): D_SQWC gives TQWC quadwords to move, then SQWC to skip in main memory.
   Returns the block to move now and what to add to MADR after it; TQWC 0 = the whole QWC. Tenchu loads its hanging
   strands this way (0x00134e00); with nothing moved they flew across the picture as grey sheets */
static u32 sqwc_block(u32 left, u32 *skip) {
    u32 sq = io_store[0xe030 / 4], t = (sq >> 16) & 0xff;
    *skip = (sq & 0xff) * 16;
    return !t || t > left ? left : t;
}

/* move QWC from MADR; returns 0 if the device stalled */
static int dma_block(int ch) {
    u32 *r = dma_regs[ch];
    u32 q = r[2] & 0xffff;
    if (!q) return 1;
    u32 n = dma_send(ch, dma_ptr(r[1], r[1] >> 31), q);
    r[1] += n * 16; r[2] = q - n;
    return n == q;
}

static void dma_continue(int ch) {
    u32 *r = dma_regs[ch];
    u32 chcr = r[0];
    int mode = (chcr >> 2) & 3;
    if (mode == 0) {
        if (!dma_block(ch)) return;
    } else if (mode == 1) {
        int tte = (chcr >> 6) & 1;
        for (int guard = 0; guard < 1 << 20; guard++) {
            if (!dma_block(ch)) return;
            if (dma_tag_end[ch]) break;
            u32 tadr = r[3];
            const u8 *tp = dma_ptr(tadr, tadr >> 31);
            u64 tag; memcpy(&tag, tp, 8);
            u32 qwc = tag & 0xffff, id = (tag >> 28) & 7, addr = (u32)(tag >> 32) & 0xfffffff0u;
            if (tag >> 63) addr |= 0x80000000u;
            int asp = (r[0] >> 4) & 3, end = 0;
            { extern int g_log_vif; if (g_log_vif && ch == 1) LOG("dma1: tag at %08x: id %u qwc %u addr %08x asp %d tte %d codes %08x %08x\n", tadr, id, qwc, addr, asp, tte, *(const u32 *)(tp + 8), *(const u32 *)(tp + 12)); }
            if (tte && (ch == 0 || ch == 1)) {
                /* upper 64 bits of the tag go to the VIF as two codes */
                u8 q[16] = {0}; memcpy(q + 8, tp + 8, 8);
                (ch == 1 ? vif1_transfer : vif0_transfer)(q, 1);
            }
            r[2] = qwc;
            switch (id) {
            case 0: r[1] = addr; r[3] = tadr + 16; end = 1; break;                       /* refe */
            case 1: r[1] = tadr + 16; r[3] = tadr + 16 + qwc * 16; break;                 /* cnt  */
            case 2: r[1] = tadr + 16; r[3] = addr; break;                                 /* next */
            case 3: case 4: r[1] = addr; r[3] = tadr + 16; break;                         /* ref/refs */
            case 5:                                                                       /* call */
                r[1] = tadr + 16;
                if (asp < 2) { r[4 + asp] = tadr + 16 + qwc * 16; asp++; }
                r[3] = addr; break;
            case 6:                                                                       /* ret  */
                r[1] = tadr + 16;
                if (asp > 0) { asp--; r[3] = r[4 + asp]; } else end = 1;
                break;
            case 7: r[1] = tadr + 16; end = 1; break;                                     /* end  */
            }
            if ((tag >> 31) & 1 && (chcr & 0x80)) end = 1;   /* IRQ with TIE */
            r[0] = (r[0] & 0x0000ffcfu) | (asp << 4) | ((u32)(tag >> 16) & 0xffff0000u);
            dma_tag_end[ch] = end;
        }
        if (!dma_block(ch)) return;
    } else if (mode == 2 && ch == 9) {
        for (u32 left = r[2] & 0xffff, n, skip; left; left -= n) {
            n = sqwc_block(left, &skip);
            for (u32 k = 0; k < n; k++, r[1] += 16) dma_send(ch, dma_ptr(r[1], 0), 1);
            r[1] += skip;
        }
    } else {
        static int once; if (!once++) LOG("dma: ch%d mode %d unsupported, nothing moved\n", ch, mode);
    }
    r[2] = 0;
    r[0] &= ~0x100u;
    dmac_raise(ch);
    { extern int g_log_vif; if (g_log_vif && (ch == 1 || ch == 2)) LOG("dma%d: done\n", ch); }
    if (ch == 1) path3_flush_if_idle();   /* VIF1 done: nothing will unmask PATH3 now */
}

static void dma_run(int ch) {
    if (ch == 1) g_vif_entry = "dma_run";
    u32 *r = dma_regs[ch];
    if (ch == 8) {   /* fromSPR: normal and interleave */
        u32 sadr = r[8] & 0x3ff0, madr = r[1];
        for (u32 left = r[2] & 0xffff, n, skip = 0; left; left -= n, madr += skip) {
            n = ((r[0] >> 2) & 3) == 2 ? sqwc_block(left, &skip) : left;
            for (u32 k = 0; k < n; k++) {
                memcpy(dma_ptr(madr, 0), ee_spr + sadr, 16);
                madr += 16; sadr = (sadr + 16) & 0x3ff0;
            }
        }
        r[1] = madr; r[8] = sadr; r[2] = 0;
        r[0] &= ~0x100u;
        dmac_raise(ch);
        return;
    }
    if (ch == 5 || ch == 6 || ch == 7) {
        if (g_log_io) LOG("dma: direct SIF%d start ignored\n", ch - 5);
        r[0] &= ~0x100u;
        dmac_raise(ch);
        return;
    }
    if (ch == 1 && !(r[0] & 1) && ((r[0] >> 2) & 3) == 0) {
        /* VIF1 towards memory, normal mode: the FIFO is reversed and carries a GS
         * local->host transfer (gs.c). Done at once. */
        void gs_readback(u8 *dst, u32 n);
        u32 q = r[2] & 0xffff;
        { extern u64 n_rb_syncs, n_rb_qw; n_rb_syncs++; n_rb_qw += q; }
        gst_sync(); { extern int g_log_gs; if (g_log_gs) LOG("dma1: read-back of %u qw to %08x\n", q, r[1]); }
        for (u32 k = 0; k < q; k++) gs_readback(dma_ptr(r[1] + k * 16, r[1] >> 31), 16);
        r[1] += q * 16; r[2] = 0;
        r[0] &= ~0x100u;
        dmac_raise(ch);
        return;
    }
    if (((r[0] >> 2) & 3) == 1) { r[2] = 0; dma_tag_end[ch] = 0; }   /* chain: start at TADR */
    { extern int g_log_vif; if (g_log_vif && (ch == 1 || ch == 2)) LOG("dma%d: start, tadr %08x, ra %08x, p3 mask %d wait %d, ch1 %s\n", ch, r[3], ee.r[31].w[0], !p3_unmasked, p3_wait, (dma_regs[1][0] & 0x100) ? "busy" : "idle"); }
    if (ch == 1) p3_kicked = 0;   /* a new VIF1 list: PATH3 for it not kicked yet */
    if (ch == 2) {
        p3_kicked = 1;
        p3_left = 0; p3_inpkt = 0; p3_eop = 0;
        if (p3_wait) {   /* VIF1 waits at a MSKPATH3 0: this chain's first packet is its texture */
            p3_wait = 0;
            path3_one_packet();
            vif1_path3_release();
            return;
        }
    }
    dma_continue(ch);
}

/* a stalled device let go: carry on if the channel is still running */
void dma_resume(int ch) {
    if (ch == 1) g_vif_entry = "dma_resume";
    if ((dma_regs[ch][0] & 0x100) && (dmac_ctrl & 1)) dma_continue(ch);
}

/* ---- timers ------------------------------------------------------------- */
static const u32 tim_div[4] = { 2, 32, 512, 9371 };     /* EE cycles per tick */
static u32 tim_count(int t) {
    return (u32)((ee.cycles - tim_base[t]) / tim_div[tim_mode[t] & 3]) & 0xffff;
}
/* Timer interrupts (INTC 9 + timer): overflow with T_MODE.OVFE (0x200) and compare
 * with CMPE (0x100), while the timer counts (CUE, 0x80). Mat Hoffman 2 counts timer 0
 * overflows for its clock. tim_irq_at = when the next one is due, 0 = none. ZRET
 * (count reset at compare) is not modelled. */
static u64 tim_ovf_at[4], tim_cmp_at[4];
static void tim_plan(int t) {
    u32 m = tim_mode[t]; u64 d = tim_div[m & 3], period = 0x10000ull * d;
    tim_ovf_at[t] = tim_cmp_at[t] = 0;
    if (!(m & 0x80)) return;
    u64 el = ee.cycles - tim_base[t];
    if (m & 0x200) tim_ovf_at[t] = tim_base[t] + (el / period + 1) * period;
    if (m & 0x100) {
        u64 at = tim_base[t] + (el / period) * period + (u64)(tim_comp[t] & 0xffff) * d;
        if (at <= ee.cycles) at += period;
        tim_cmp_at[t] = at;
    }
    if (tim_ovf_at[t]) ee_set_event(tim_ovf_at[t]);
    if (tim_cmp_at[t]) ee_set_event(tim_cmp_at[t]);
}
u64 hw_timer_next(void) {
    u64 n = ~0ull;
    for (int t = 0; t < 4; t++) {
        if (tim_ovf_at[t] && tim_ovf_at[t] < n) n = tim_ovf_at[t];
        if (tim_cmp_at[t] && tim_cmp_at[t] < n) n = tim_cmp_at[t];
    }
    return n;
}
void hw_timer_event(void) {
    for (int t = 0; t < 4; t++) {
        int hit = (tim_ovf_at[t] && ee.cycles >= tim_ovf_at[t]) || (tim_cmp_at[t] && ee.cycles >= tim_cmp_at[t]);
        if (!hit) continue;
        intc_raise(9 + t);
        tim_plan(t);
    }
}

/* ---- register access ---------------------------------------------------- */
static int dma_chan(u32 off, int *reg) {
    for (int c = 0; c < 10; c++)
        if (off >= dma_base[c] && off < dma_base[c] + 0x100) { *reg = (off - dma_base[c]) >> 4; return c; }
    return -1;
}

static u32 io_read32_raw(u32 a) {
    u32 pa = a & 0x1fffffff;
    if (pa >= 0x10000000 && pa < 0x10010000) {
        u32 off = pa & 0xffff;
        if (off < 0x2000) {
            int t = off >> 11, reg = (off >> 4) & 3;
            if (reg == 0) return tim_count(t);
            if (reg == 1) return tim_mode[t];
            if (reg == 2) return tim_comp[t];
            return tim_hold[t];
        }
        if (off >= 0x2000 && off < 0x3000) return ipu_read32(off);
        int reg, c = dma_chan(off, &reg);
        if (c >= 0) return dma_regs[c][reg];
        switch (off) {
        case 0xe000: return dmac_ctrl;
        case 0xe010: return dmac_stat;
        case 0xe020: return dmac_pcr;
        case 0xf000: return intc_stat | intc_seen;
        case 0xf010: return intc_mask;
        case 0xf200: return sif_get_reg(1);
        case 0xf210: return sif_get_reg(2);
        case 0xf220: return sif_get_reg(3);
        case 0xf230: return sif_get_reg(4);
        case 0xf520: return io_store[0xf590 / 4];
        case 0x3020: return 0;       /* GIF_STAT: idle */
        }
        if (off >= 0x3800 && off < 0x4000) { u32 vif_reg_read(int, u32); return vif_reg_read(off >= 0x3c00, off & 0x3ff); }
        if (g_log_io) LOG("io: r32 %08x\n", a);
        return io_store[off / 4];
    }
    if (pa >= 0x12000000 && pa < 0x12002000) {
        if (pa == 0x12001000) { gst_apply_csr(); return gs_csr; }
        if (pa == 0x12001010) return gs_imr;
        /* BUSDIR, SIGLBLID and the rest above CSR are not modelled: read 0. They used
           to fall into the index of gs_priv and returned a display register. */
        if (pa >= 0x12001000) { static int once; if (!once++) LOG("gs: read of %08x (not modelled, 0)\n", a); return 0; }
        return (u32)gs_priv[(pa >> 4) & 0x1f];
    }
    if (pa >= 0x1fc00000 && pa < 0x20000000) return 0;
    LOG("io: r32 unmapped %08x\n", a);
    return 0;
}

/* Poll loops: the game waits for vblank by re-reading INTC_STAT in a tight
 * loop (WaitVSync 0x1de520), and similar for DMA/VIF/SIF status. Nothing a
 * status register shows can change before the next scheduled event, so after
 * 4 identical reads of one register within 256 cycles of each other, time
 * jumps to that event. Timers (their counts move with time) and the IPU are
 * left alone. --log-io turns it off only for logging clarity. */
u64 n_poll_skips, n_poll_skipped_cycles;
/* POLL_STATS=1: emulated time skipped per polled register and return address, printed at exit */
static struct { u32 pa, ra, v; u64 n, cyc; } pstat[64]; static int npstat;
static void poll_report(void) {
    for (int i = 0; i < npstat; i++) LOG("hw: poll skip %08x = %08x ra %08x: %llu times, %.2f s\n", pstat[i].pa, pstat[i].v, pstat[i].ra,
        (unsigned long long)pstat[i].n, pstat[i].cyc / 294912000.0);
}
static void poll_stat(u32 pa, u32 ra, u64 cyc, u32 v) {
    static int on = -1; if (on < 0) { on = getenv("POLL_STATS") != 0; if (on) atexit(poll_report); }
    if (!on) return;
    int i = 0; for (; i < npstat; i++) if (pstat[i].pa == pa && pstat[i].ra == ra) break;
    if (i == npstat) { if (npstat == 64) return; npstat++; pstat[i].pa = pa; pstat[i].ra = ra; }
    pstat[i].n++; pstat[i].cyc += cyc; pstat[i].v = v;
}
u64 n_csr_syncs, n_csr_early, n_rb_syncs, n_rb_qw;   /* full GS drains: CSR spins, FINISH answered early, read-backs */
u32 g_csr_spin_ra;   /* EE return address of the latest CSR spin (main.c prints it) */
static int g_fin_armed;   /* the game cleared CSR.FINISH since the last early answer (io_write32) */
static inline int pollable(u32 pa, u32 v) {
    if (pa >= 0x10000000 && pa < 0x10003000) return 0;     /* timers, IPU */
    /* a DMA channel's CHCR with STR clear: the channel is idle, nothing to wait for. Tenchu's frame
       code reads D1/D2_CHCR from several sceDmaSync/sceDmaSend calls in a row; counted as a spin, each
       frame jumped to the next vblank (11.6 s of 56 s skipped, the game ran at 20 fps) */
    if (pa >= 0x10008000 && pa < 0x1000e000 && (pa & 0x3ff) == 0 && !(v & 0x100)) return 0;   /* every channel's CHCR (ch8/9 at d000/d400) */
    /* GS CSR has its own rule in io_read32 (it depends on the graphics thread) */
    return pa >= 0x10003000 && pa < 0x10010000;
}
u32 io_read32(u32 a) {
    u32 v = io_read32_raw(a), pa = a & 0x1fffffff;
    static u32 last_pa, last_v; static u64 last_cyc; static int reps;
    if (pa == last_pa && v == last_v && ee.cycles - last_cyc < 256 && pollable(pa, v)) {
        if (reps + 1 >= 4 && pa == 0x1000a000 && ch2_pending() && !(dma_regs[1][0] & 0x100)) {
            /* the game spins on D2_CHCR while PATH3 is held with VIF1 idle: send it instead of skipping time */
            path3_flush_if_idle(); reps = 0;
            v = io_read32_raw(a); last_pa = pa; last_v = v; last_cyc = ee.cycles;
            return v;
        }
        if (++reps >= 4 && ee.next_event > ee.cycles) {
            poll_stat(pa, ee.r[31].w[0], ee.next_event - ee.cycles, v);
            n_poll_skips++; n_poll_skipped_cycles += ee.next_event - ee.cycles;
            ee.cycles = ee.next_event;
            reps = 0;
        }
    } else if (pa == 0x12001000 && pa == last_pa && v == last_v && ee.cycles - last_cyc < 256) {
        /* The game spins on CSR.FINISH while the graphics thread still has its list
           (Mat Hoffman 2 does at every frame end). Wait for the thread here instead of
           burning emulated time: a slow host then no longer stretches the game's frames
           over many vblanks, and runs are repeatable. */
        /* Always the same steps, whatever the thread was doing: drain it, read
           again, and only if nothing changed jump to the next event. (Skipping
           only when the thread happened to be idle made emulated time depend on
           host speed, so scripted runs drifted apart.) */
        if (++reps >= 4) {
            int gst_take_finish(void);
            reps = 0;
            /* answer early only for a spin that waits for FINISH: the game cleared it
               (g_fin_armed) and it is still clear. A spin on another CSR bit (VSINT,
               SIGNAL) must not use up a queued FINISH, or the real one is swallowed later. */
            if (g_fin_armed && !(v & 2) && gst_take_finish()) {   /* the FINISH it waits for is queued: answer now (gsthread.c) */
                g_fin_armed = 0; n_csr_early++;
                gs_csr |= 2;
                if (!(gs_imr & 0x200)) intc_raise(0);
                last_pa = pa; last_v = v = io_read32_raw(a); last_cyc = ee.cycles;
                return v;
            }
            n_csr_syncs++; g_csr_spin_ra = ee.r[31].w[0];
            gst_sync(); u32 v2 = io_read32_raw(a);
            if (v2 == v && ee.next_event > ee.cycles) {
                n_poll_skips++; n_poll_skipped_cycles += ee.next_event - ee.cycles;
                ee.cycles = ee.next_event;
            }
            v = v2;
        }
    } else reps = 0;
    last_pa = pa; last_v = v; last_cyc = ee.cycles;
    return v;
}

void io_write32(u32 a, u32 v) {
    u32 pa = a & 0x1fffffff;
    if (pa >= 0x10000000 && pa < 0x10010000) {
        u32 off = pa & 0xffff;
        if (off < 0x2000) {
            int t = off >> 11, reg = (off >> 4) & 3;
            if (reg == 0) { tim_base[t] = ee.cycles - (u64)(v & 0xffff) * tim_div[tim_mode[t] & 3]; tim_plan(t); return; }
            if (reg == 1) {
                u32 cnt = tim_count(t);                       /* a new clock keeps the count */
                tim_mode[t] = v & ~0xc00u;
                tim_base[t] = ee.cycles - (u64)cnt * tim_div[tim_mode[t] & 3];
                tim_plan(t); return;
            }
            if (reg == 2) { tim_comp[t] = v; tim_plan(t); return; }
            tim_hold[t] = v; return;
        }
        if (off >= 0x4000 && off < 0x8000) {   /* FIFOs written word-wise: rare */
            if (g_log_io) LOG("io: fifo w32 %08x\n", a);
            return;
        }
        if (off >= 0x3800 && off < 0x4000) { void vif_reg_write(int, u32, u32); vif_reg_write(off >= 0x3c00, off & 0x3ff, v); return; }
        if (off == 0x2000) { ipu_write_cmd(v); return; }
        if (off == 0x2010) { ipu_write_ctrl(v); return; }
        int reg, c = dma_chan(off, &reg);
        if (c >= 0) {
            dma_regs[c][reg] = v;
            if (reg == 0 && (v & 0x100) && (dmac_ctrl & 1)) {
                if (c == 3 || c == 4) ipu_dma_start(c); else dma_run(c);
            }
            return;
        }
        switch (off) {
        case 0xe000: dmac_ctrl = v; return;
        case 0xe010:
            dmac_stat &= ~(v & 0xffff);
            dmac_stat ^= v & 0xffff0000u;
            return;
        case 0xe020: dmac_pcr = v; return;
        case 0xf000: intc_stat &= ~v; intc_seen &= ~v; return;
        case 0xf010: intc_mask ^= v; return;
        case 0xf200: sif_set_reg(1, v); return;
        case 0xf210: sif_set_reg(2, v); return;
        case 0xf220: sif_set_reg(3, v); return;
        case 0xf230: sif_set_reg(4, v); return;
        }
        if (g_log_io) LOG("io: w32 %08x = %08x\n", a, v);
        io_store[off / 4] = v;
        return;
    }
    if (pa >= 0x12000000 && pa < 0x12002000) {
        if (pa == 0x12001000) {
            if (v & 0x200) gs_csr &= ~0x1fu;      /* reset */
            gs_csr &= ~(v & 0x1f);
            if (v & 2) g_fin_armed = 1;           /* FINISH cleared: a spin on it may follow (early FINISH, io_read32) */
            return;
        }
        if (pa == 0x12001010) { gs_imr = v; return; }
        /* the rest of 0x12001000+ (upper halves of CSR/IMR from a 64-bit store, BUSDIR,
           SIGLBLID) must not land in the display registers: a `sd` to CSR used to clear
           PMODE through the index wrap and the picture went off */
        if (pa >= 0x12001000) return;
        if (pa & 4) { gs_priv[(pa >> 4) & 0x1f] = (gs_priv[(pa >> 4) & 0x1f] & 0xffffffffull) | ((u64)v << 32); return; }
        gs_priv[(pa >> 4) & 0x1f] = (gs_priv[(pa >> 4) & 0x1f] & ~0xffffffffull) | v;
        return;
    }
    LOG("io: w32 unmapped %08x = %08x\n", a, v);
}

u64 io_read64(u32 a) {
    u32 pa = a & 0x1fffffff;
    if (pa >= 0x12000000 && pa < 0x12002000) {
        if (pa == 0x12001000) return io_read32(a);   /* same path as a 32-bit read: applies FINISH/SIGNAL posted by the graphics thread */
        if (pa == 0x12001010) return gs_imr;
        if (pa >= 0x12001000) return io_read32(a);   /* BUSDIR, SIGLBLID...: 0, as in io_read32_raw */
        return gs_priv[(pa >> 4) & 0x1f];
    }
    return io_read32(a) | ((u64)io_read32(a + 4) << 32);
}
void io_write64(u32 a, u64 v) {
    u32 pa = a & 0x1fffffff;
    if (pa >= 0x12000000 && pa < 0x12001000) {
        gs_priv[(pa >> 4) & 0x1f] = v; return;
    }
    io_write32(a, (u32)v);
    if ((pa & 0xf) == 0 && !(pa >= 0x10000000 && pa < 0x10010000)) io_write32(a + 4, (u32)(v >> 32));
}
void io_read128(u32 a, r128 *v) {
    u32 pa = a & 0x1fffffff;
    memset(v, 0, 16);
    if (pa == 0x10007000) { ipu_fifo_read(v->b); return; }
    if (pa >= 0x10004000 && pa < 0x10008000) return;   /* FIFO reads */
    v->d[0] = io_read64(a);
}
void io_write128(u32 a, const r128 *v) {
    u32 pa = a & 0x1fffffff;
    if (pa == 0x10004000) { vif0_transfer(v->b, 1); return; }
    if (pa == 0x10005000) { vif1_transfer(v->b, 1); return; }
    if (pa == 0x10006000) { gif_dma(v->b, 1, 3); return; }
    if (pa == 0x10007010) { ipu_fifo_write(v->b); return; }
    io_write64(a, v->d[0]);
}
u16 io_read16(u32 a) { return (u16)(io_read32(a & ~3u) >> ((a & 2) * 8)); }
u8  io_read8(u32 a)  { return (u8)(io_read32(a & ~3u) >> ((a & 3) * 8)); }
void io_write16(u32 a, u16 v) {
    u32 pa = a & 0x1fffffff;
    if (pa >= 0x10000000 && pa < 0x10010000) {
        int reg, c = dma_chan(pa & 0xffff, &reg);
        if (c >= 0 && reg == 0 && (pa & 2) == 0) { io_write32(a, (dma_regs[c][0] & 0xffff0000u) | v); return; }
    }
    u32 old = io_read32(a & ~3u), sh = (a & 2) * 8;
    io_write32(a & ~3u, (old & ~(0xffffu << sh)) | ((u32)v << sh));
}
void io_write8(u32 a, u8 v) {
    u32 pa = a & 0x1fffffff;
    if (pa == 0x1000f180) { fputc(v, stdout); return; }   /* KPUTCHAR */
    u32 old = io_read32(a & ~3u), sh = (a & 3) * 8;
    if ((pa & 0xffff) >= 0xe000 && (pa & 0xffff) < 0xf100) old = 0;   /* ack-style regs */
    io_write32(a & ~3u, (old & ~(0xffu << sh)) | ((u32)v << sh));
}
