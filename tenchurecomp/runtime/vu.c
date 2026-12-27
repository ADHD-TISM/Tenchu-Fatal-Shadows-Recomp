/* VU micro mode interpreter for VU0 and VU1.
 *
 * A microprogram runs to its E bit when MSCAL/MSCNT (VIF) or VCALLMS (EE)
 * starts it. Each 64-bit pair runs upper and lower together: the upper
 * result is computed first and committed after the lower op, so neither sees
 * the other's write and the upper wins if both write one register. Branches
 * have one delay slot, the E bit one more pair. FMAC hazards stall on
 * hardware, so results are visible at once here; Q and P do not stall, so
 * DIV/SQRT/RSQRT and the EFU ops land after their latency (in pairs) unless
 * WAITQ/WAITP. MAC/status/clip flags have no delay. XGKICK sends the GIF
 * packet on path 1 one pair later (vu1_kick_issue, KICK_DELAY). VU0 uses the
 * EE's COP2 registers. */
#include "vu_core.h"

vf128 vu1_vf[32], vu1_acc;
u32 vu1_vi[32];
fr vu1_q, vu1_i;
vu_t VU[2] = { [0].pl = &VU[0].pipe, [1].pl = &VU[1].pipe };
static int vu_ready;
int vu_no_kick;          /* VU_CHECK: the reference run must not send GIF data */

static void vu_setup(void) {
    if (vu_ready) return;
    vu_ready = 1;
    VU[0].vf = ee.vf; VU[0].vi = ee.vi; VU[0].acc = &ee.vacc; VU[0].q = &ee.vq; VU[0].i = &ee.vi_reg;
    VU[0].mem = vu0_mem; VU[0].qmask = 0xff; VU[0].code = vu0_code; VU[0].cmask = 0xfff;
    VU[1].vf = vu1_vf; VU[1].vi = vu1_vi; VU[1].acc = &vu1_acc; VU[1].q = &vu1_q; VU[1].i = &vu1_i;
    VU[1].mem = vu1_mem; VU[1].qmask = 0x3ff; VU[1].code = vu1_code; VU[1].cmask = 0x3fff; VU[1].rf1 = 1;
    vu1_vf[0].f[3] = 1.0f;
}

/* ---- XGKICK: walk the GIF packet in VU1 memory up to EOP --------------------- */
static void vu_dump(void) {
    /* called on every XGKICK: read the environment once (getenv was 40% of level time) */
    static int done, init; static const char *d; static u64 at;
    if (done) return;
    if (!init) { init = 1; d = getenv("VU_DUMP"); const char *a = getenv("VU_DUMP_AT"); at = a ? strtoull(a, 0, 10) : 0; if (!d) done = 1; }
    if (done || g_frame < at) return;
    done = 1;
    char name[512]; FILE *f;
    snprintf(name, sizeof name, "%s/vu1_code.bin", d); if ((f = fopen(name, "wb"))) { fwrite(vu1_code, 1, sizeof vu1_code, f); fclose(f); }
    snprintf(name, sizeof name, "%s/vu1_mem.bin", d); if ((f = fopen(name, "wb"))) { fwrite(vu1_mem, 1, sizeof vu1_mem, f); fclose(f); }
    LOG("vu: dumped VU1 code and memory to %s\n", d);
}

#undef xgkick
static u32 vu1_prog_pc;
static const u8 *kick_src;   /* the memory the packet is read from: VU1's, or kick_mem */
void vu_xgkick(vu_t *v, u32 addr) {
    const u8 *src = kick_src ? kick_src : MEMP(v);
    vu_dump();
    { extern int g_log_gs; if (g_log_gs >= 2) LOG("vu1: xgkick %04x from program %04x\n", addr, vu1_prog_pc); }
    {   /* debug: VU_SKIP_PROG=<hex pc> drops that program's GS output (which program draws what) */
        static int init; static u32 skip = ~0u;
        if (!init) { init = 1; const char *e = getenv("VU_SKIP_PROG"); if (e) skip = (u32)strtoul(e, 0, 16); }
        if (vu1_prog_pc == skip) return;
    }
    for (int guard = 0; guard < 1024; guard++) {
        u64 lo; memcpy(&lo, src + ((addr & QMASK(v)) << 4), 8);
        u32 nloop = lo & 0x7fff, eop = (lo >> 15) & 1, flg = (lo >> 58) & 3, nreg = (lo >> 60) & 15;
        if (!nreg) nreg = 16;
        u32 n = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        for (u32 k = 0; k <= n; ) {   /* in runs that do not wrap at the end of VU memory */
            u32 a = (addr + k) & QMASK(v), run = QMASK(v) + 1 - a;
            if (run > n + 1 - k) run = n + 1 - k;
            gif_transfer(src + (a << 4), run, 1);
            k += run;
        }
        addr += n + 1;
        if (eop) return;
    }
}
#define xgkick vu_xgkick

/* PATH1 read timing. The GIF reads an XGKICKed packet from VU1 memory while
 * the program runs on, one qword every vu1_kick_delay pairs (KICK_DELAY,
 * default 2; 0 = the whole packet at the kick, the old behaviour). WRC's VU1
 * programs depend on it: some kick after writing only the GIF tag and the
 * first vertex and store the rest of the packet in the pairs that follow.
 * Each qword is copied into kick_mem when the reader reaches it; the packet
 * goes to the GIF once its EOP tag's data is read. A new XGKICK (the VU
 * stalls on hardware) or the program's end reads the rest at once. */
int vu1_kick_pend, vu1_kick_delay = 2;
static u32 kick_addr, kick_done, kick_need, kick_tag, kick_eop;
static u32 kick_t0;   /* tick of the XGKICK */
static u8 kick_mem[0x4000];
static void kick_read_one(void) {
    vu_t *v = &VU[1];
    u32 a = (kick_addr + kick_done) & QMASK(v);
    memcpy(kick_mem + (a << 4), qptr(v, a), 16);
    if (kick_done == kick_tag && !kick_eop) {   /* a GIF tag: where the next one is */
        u64 lo; memcpy(&lo, kick_mem + (a << 4), 8);
        u32 nloop = lo & 0x7fff, flg = (lo >> 58) & 3, nreg = (lo >> 60) & 15;
        if (!nreg) nreg = 16;
        u32 n = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        kick_eop = (lo >> 15) & 1;
        kick_tag += n + 1;
        kick_need = kick_tag;                    /* to the end of this tag's data, or the next tag */
        if (!kick_eop) kick_need++;
        if (kick_need > 1024 * 16) { kick_need = kick_done + 1; kick_eop = 1; }   /* runaway chain: stop */
    }
    kick_done++;
}
u32 vu1_kick_pc;
/* debug: VU_RING=1 with VU_TRACE keeps the last VU_RING_N traced pairs; KICK_CHECK dumps them at the first bad vertex */
#define VU_RING_N 3000
static char vu_ring[VU_RING_N][232]; static u64 vu_ring_at; static int vu_ring_on;
static void vu_ring_dump(void) {
    static int done; if (done++ || !vu_ring_on) return;
    u64 s = vu_ring_at > VU_RING_N ? vu_ring_at - VU_RING_N : 0;
    for (u64 k = s; k < vu_ring_at; k++) LOG("ring %s\n", vu_ring[k % VU_RING_N]);
}
/* debug: KICK_CHECK=1 logs packed XYZ2/XYZF2 vertices with Z 0x80000000 or 0x7fffffff
   (an overflowed FTOI: a vertex behind the camera) with the kick's pc */
static void kick_check(const u8 *mem, u32 addr) {
    static int on = -1; static int n; static u64 from;   /* KICK_CHECK=<first frame> */
    if (on < 0) { const char *e = getenv("KICK_CHECK"); on = e != 0; if (e) from = strtoull(e, 0, 10); }
    if (!on || n > 3000 || g_frame < from) return;
    for (int guard = 0; guard < 64; guard++) {
        u64 lo, hi; memcpy(&lo, mem + ((addr & 0x3ff) << 4), 8); memcpy(&hi, mem + ((addr & 0x3ff) << 4) + 8, 8);
        u32 nloop = lo & 0x7fff, eop = (lo >> 15) & 1, flg = (lo >> 58) & 3, nreg = (lo >> 60) & 15;
        if (!nreg) nreg = 16;
        if (flg != 0) return;
        for (u32 i = 0; i < nloop; i++) for (u32 r = 0; r < nreg; r++) {
            u32 reg = (hi >> (4 * r)) & 15, a = (addr + 1 + i * nreg + r) & 0x3ff;
            if (reg != 4 && reg != 5) continue;
            u32 w[4]; memcpy(w, mem + (a << 4), 16);
            u32 z = reg == 5 ? w[2] : (w[2] >> 4) & 0xffffff;
            if (z == 0x80000000u || z == 0x7fffffffu || (w[0] & 0xffff) < 0x100) {
                n++;
                if (vu1_kick_pc == 0x1618 || vu1_kick_pc == 0x2160 || vu1_kick_pc == 0x2188) vu_ring_dump();   /* the clipper outputs */
                LOG("kick-check: frame %llu program %04x kick at %04x, packet %03x vertex %u: x %04x y %04x z %08x adc %u\n",
                    (unsigned long long)g_frame, vu1_prog_pc, vu1_kick_pc, addr & 0x3ff, i, w[0] & 0xffff, w[1] & 0xffff, w[2], (w[3] >> 15) & 1);
            }
        }
        addr += 1 + nloop * nreg;
        if (eop) return;
    }
}
static void kick_send(void) {
    kick_check(kick_mem, kick_addr);
    vu1_kick_pend = 0;
    kick_src = kick_mem;                 /* vu_xgkick walks the packet as the GIF read it */
    vu_xgkick(&VU[1], kick_addr);
    kick_src = 0;
}
void vu1_kick_now(void) {
    while (!(kick_eop && kick_done >= kick_need)) kick_read_one();
    kick_send();
}
/* the reads the GIF has done by this tick: the tag at the kick, then one every
   vu1_kick_delay ticks (reading at every pair gave the same snapshots) */
void vu1_kick_catchup(u32 tick) {
    u32 want = 1 + (tick - kick_t0) / (u32)vu1_kick_delay;
    while (vu1_kick_pend && kick_done < want) {
        kick_read_one();
        if (kick_eop && kick_done >= kick_need) kick_send();
    }
}
void vu1_kick_issue(u32 addr, u32 tick) {
    if (vu1_kick_pend) vu1_kick_now();   /* the GIF finishes one packet before it takes the next */
    if (vu1_kick_delay <= 0) { vu_xgkick(&VU[1], addr); return; }
    kick_addr = addr; kick_done = kick_tag = kick_eop = 0; kick_need = 1; kick_t0 = tick;
    vu1_kick_pend = 1;
    kick_read_one();                     /* the tag at once */
    if (kick_eop && kick_done >= kick_need) kick_send();
}

/* ---- VU1 code snapshots ---------------------------------------------------------------
 * MPG writes that change VU1 micro memory bump vu1_code_gen (vif.c). The code
 * is then hashed again; VU_RECORD=<dir> writes each new snapshot there as
 * vu1_<hash>.bin plus the entry points used (vu1_<hash>.pcs) for the VU1
 * recompiler (tools/recomp_vu.py). */
u32 vu1_code_gen = 1;
static u32 seen_gen;
u64 vu1_code_hash;
static const char *rec_dir;
static int rec_init;
typedef struct { u64 hash; u16 pcs[64]; int npcs; } snap_t;
static snap_t snaps[64]; static int nsnaps; static snap_t *cur_snap;

static u64 hash_mem(const u8 *m, int n) {
    u64 h = 0xcbf29ce484222325ull;
    const u64 *p = (const u64 *)m;
    for (int i = 0; i < n / 8; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
    return h;
}
static u64 hash_code(void) { return hash_mem(vu1_code, 0x4000); }

static void rec_pcs(snap_t *s) {
    if (!rec_dir) return;
    char name[512]; snprintf(name, sizeof name, "%s/vu1_%016llx.pcs", rec_dir, (unsigned long long)s->hash);
    FILE *f = fopen(name, "w"); if (!f) return;
    for (int i = 0; i < s->npcs; i++) fprintf(f, "%04x\n", s->pcs[i]);
    fclose(f);
}

/* VU_CODE_WATCH=1 (tests; kernel.c calls it each vblank): VU1 micro memory is
 * also mapped for EE stores (hw.c), and those do not bump vu1_code_gen, so
 * compiled code would run for a stale snapshot (Codex). The code is hashed
 * once a frame; a change the generation did not see is logged (5 at most).
 * Racy with the VU stage thread by design: a hint for coverage runs, not a fix. */
void vu1_code_watch(void) {
    static int on = -1; if (on < 0) { const char *e = getenv("VU_CODE_WATCH"); on = e && *e == '1'; }
    if (!on) return;
    static u32 gen; static u64 h; static int nlog;
    u64 now = hash_code();
    if (gen == vu1_code_gen && h && now != h && nlog < 5) { nlog++; LOG("vu: VU1 code changed without an upload (EE store?) at frame %llu\n", (unsigned long long)g_frame); }
    gen = vu1_code_gen; h = now;
}
static void vu1_code_check(u32 pc) {
    if (!rec_init) { rec_init = 1; rec_dir = getenv("VU_RECORD"); }
    if (seen_gen != vu1_code_gen) {
        seen_gen = vu1_code_gen;
        vu1_code_hash = hash_code();
        cur_snap = 0;
        for (int i = 0; i < nsnaps; i++) if (snaps[i].hash == vu1_code_hash) cur_snap = &snaps[i];
        if (!cur_snap && nsnaps < 64) {
            cur_snap = &snaps[nsnaps++]; cur_snap->hash = vu1_code_hash; cur_snap->npcs = 0;
            LOG("vu: VU1 code snapshot %016llx (%d so far)\n", (unsigned long long)vu1_code_hash, nsnaps);
            if (rec_dir) {
                char name[512]; snprintf(name, sizeof name, "%s/vu1_%016llx.bin", rec_dir, (unsigned long long)vu1_code_hash);
                FILE *f = fopen(name, "wb"); if (f) { fwrite(vu1_code, 1, 0x4000, f); fclose(f); }
            }
        }
    }
    if (!cur_snap) return;
    for (int i = 0; i < cur_snap->npcs; i++) if (cur_snap->pcs[i] == pc) return;
    if (cur_snap->npcs < 64) { cur_snap->pcs[cur_snap->npcs++] = (u16)pc; rec_pcs(cur_snap); }
}

static void vu_interp_state(vu_t *v, u32 pc, int n, int end_after, int branch_pending, u32 branch_to);
static void vu_interp(vu_t *v, u32 pc, int n) { vu_interp_state(v, pc, n, -1, 0, 0); }
static u64 n_rec_fallback, n_rec0_fallback;
static u64 vu0_code_hash;
/* a recompiled program jumped to a pair the recompiler did not generate */
void vu_rec_fallback(vu_t *v, u32 next, int ea, int bp, u32 bt) {
    if (v == &VU[0]) {   /* VU0 runs on the EE thread: nothing shared with the VU1 list below */
        static int told; if (!n_rec0_fallback++ || told < 8) { told++; LOG("vu: recompiled VU0 code jumped to %04x, not generated (vu0_%016llx.pcs)\n", next & 0x3ff8, (unsigned long long)vu0_code_hash); }
        vu_interp_state(v, next, 0, ea, bp, bt); return;
    }
    static struct { u16 pc; u64 hash; } seen[64]; static int nseen;   /* by pc and program: two programs can miss the same pc (Codex) */
    n_rec_fallback++;
    u16 p = (u16)(next & 0x3ff8); int k;
    for (k = 0; k < nseen && !(seen[k].pc == p && seen[k].hash == vu1_code_hash); k++) {}
    if (k == nseen && nseen < 64) { seen[nseen].pc = p; seen[nseen].hash = vu1_code_hash; nseen++; LOG("vu: recompiled VU1 code jumped to %04x, not generated (add it as an entry to vu1_%016llx.pcs)\n", p, (unsigned long long)vu1_code_hash); }
    vu_interp_state(v, next, 1, ea, bp, bt);
}
/* a run starts at a pc that was not recorded as an entry (VU_RECORD): the
 * clamp analysis did not start from it, so it is interpreted */
void vu_rec_new_entry(vu_t *v, u32 pc) {
    if (v == &VU[0]) {
        static int told; n_rec0_fallback++;
        if (told < 8) { told++; LOG("vu: VU0 run starts at %04x, not a known entry: interpreted (vu0_%016llx.pcs)\n", pc & 0x3ff8, (unsigned long long)vu0_code_hash); }
        vu_interp(v, pc, 0); return;
    }
    static u16 seen[64]; static int nseen;
    u16 p = (u16)(pc & 0x3ff8); int k;
    for (k = 0; k < nseen && seen[k] != p; k++) {}
    if (k == nseen && nseen < 64) { seen[nseen++] = p; LOG("vu: VU1 run starts at %04x, not a recorded entry: interpreted (record it with VU_RECORD)\n", p); }
    vu_interp(v, pc, 1);
}
#if __has_include("vu1_rec.h")
#include "vu1_rec.h"
#else
static const struct { u64 hash; void (*fn)(vu_t *, u32); } vu1_rec_table[] = { { 0, 0 } }, vu0_rec_table[] = { { 0, 0 } };
#endif

static void (*rec_fn)(vu_t *, u32);
static u32 rec_gen;
static int rec_mode = -1;        /* 0 interpreter only (VU_INTERP), 1 compiled, 2 compiled + check every run (VU_CHECK) */
static u64 n_rec_runs, n_check_runs, n_check_bad;


/* VU_CHECK: run the interpreter on a copy first, then the compiled code, and compare */
typedef struct { vf128 vf[32], acc; u32 vi[32]; fr q, i; u32 p, status, mac, q_pend, p_pend, tpc; int q_wait, p_wait; u8 mem[0x4000];
                 u32 clip_new, cp_val[4], fl_mac[4], fl_st[4], tick, due, cp_h, fl_h; int cp_cnt[4], cp_n, fl_cnt[4], fl_n; } vu1_snap;
static void snap_take(vu1_snap *s, vu_t *v) {
    memcpy(s->vf, VFP(v), sizeof s->vf); s->acc = *ACCP(v); memcpy(s->vi, VIP(v), sizeof s->vi);
    s->q = *v->q; s->i = *v->i; s->p = v->p; s->status = v->status; s->mac = v->mac;
    s->q_pend = v->q_pend; s->p_pend = v->p_pend; s->q_wait = v->q_wait; s->p_wait = v->p_wait; s->tpc = v->tpc;
    memcpy(s->mem, MEMP(v), (QMASK(v) + 1) << 4);
    s->clip_new = v->clip_new; s->cp_n = v->pl->cp_n; s->fl_n = v->pl->fl_n; s->cp_h = v->pl->cp_h; s->fl_h = v->pl->fl_h; s->tick = v->tick; s->due = v->due;
    memcpy(s->cp_val, v->pl->cp_val, 16); memcpy(s->cp_cnt, v->pl->cp_cnt, 16); memcpy(s->fl_mac, v->pl->fl_mac, 16); memcpy(s->fl_st, v->pl->fl_st, 16); memcpy(s->fl_cnt, v->pl->fl_cnt, 16);
}
static void snap_put(const vu1_snap *s, vu_t *v) {
    memcpy(VFP(v), s->vf, sizeof s->vf); *ACCP(v) = s->acc; memcpy(VIP(v), s->vi, sizeof s->vi);
    *v->q = s->q; *v->i = s->i; v->p = s->p; v->status = s->status; v->mac = s->mac;
    v->q_pend = s->q_pend; v->p_pend = s->p_pend; v->q_wait = s->q_wait; v->p_wait = s->p_wait; v->tpc = s->tpc;
    memcpy(MEMP(v), s->mem, (QMASK(v) + 1) << 4);
    v->clip_new = s->clip_new; v->pl->cp_n = s->cp_n; v->pl->fl_n = s->fl_n; v->pl->cp_h = s->cp_h; v->pl->fl_h = s->fl_h; v->tick = s->tick; v->due = s->due;
    memcpy(v->pl->cp_val, s->cp_val, 16); memcpy(v->pl->cp_cnt, s->cp_cnt, 16); memcpy(v->pl->fl_mac, s->fl_mac, 16); memcpy(v->pl->fl_st, s->fl_st, 16); memcpy(v->pl->fl_cnt, s->fl_cnt, 16);
}
static int snap_diff(const vu1_snap *a, const vu1_snap *b, char *why, size_t n) {
    for (int r = 0; r < 32; r++) for (int c = 0; c < 4; c++)
        if (a->vf[r].u[c] != b->vf[r].u[c]) { snprintf(why, n, "vf%d.%c %08x vs %08x", r, "xyzw"[c], a->vf[r].u[c], b->vf[r].u[c]); return 1; }
    for (int c = 0; c < 4; c++) if (a->acc.u[c] != b->acc.u[c]) { snprintf(why, n, "acc.%c", "xyzw"[c]); return 1; }
    /* MAC/status (vi16/vi17) are not compared: the recompiled code drops flag updates nothing reads */
    for (int r = 0; r < 32; r++) if (r != 16 && r != 17 && a->vi[r] != b->vi[r]) { snprintf(why, n, "vi%d %x vs %x", r, a->vi[r], b->vi[r]); return 1; }
    if (a->q.u != b->q.u || a->i.u != b->i.u || a->p != b->p) { snprintf(why, n, "q/i/p"); return 1; }
    if (a->tpc != b->tpc) { snprintf(why, n, "tpc %x vs %x", a->tpc, b->tpc); return 1; }
    for (u32 k = 0; k < sizeof a->mem; k += 4) if (memcmp(a->mem + k, b->mem + k, 4)) { snprintf(why, n, "mem qw %x", k >> 4); return 1; }
    return 0;
}

/* debug, DEP_CHECK=1: does each VU1 run depend on what the run before it wrote?
 * The run is repeated on a copy where the previous run's writes (registers and
 * memory qwords still holding its values) are put back to their old values;
 * any other difference in the result is a dependency. Report at exit. */
static int dep_on = -1;
static u64 dep_runs, dep_dep, dep_reg[64], dep_memq;
static struct { u32 pc; u64 runs, dep; } dep_pc[64]; static int dep_npc;
static void dep_report(void) {
    LOG("dep: %llu runs, %llu depend on the previous run (%llu with memory)\n", (unsigned long long)dep_runs, (unsigned long long)dep_dep, (unsigned long long)dep_memq);
    for (int r = 0; r < 64; r++) if (dep_reg[r]) LOG("dep:   %s%d changed by the previous run before a dependent run %llu times\n", r < 32 ? "vf" : "vi", r & 31, (unsigned long long)dep_reg[r]);
    for (int k = 0; k < dep_npc; k++) LOG("dep:   program %04x: %llu runs, %llu dependent\n", dep_pc[k].pc, (unsigned long long)dep_pc[k].runs, (unsigned long long)dep_pc[k].dep);
}
static void dep_check(vu_t *v, u32 pc) {
    static vu1_snap pb, pa, cur, alt, real, altr; static int have;
    static void (*prev_fn)(vu_t *, u32);
    snap_take(&cur, v);
    int k; for (k = 0; k < dep_npc && dep_pc[k].pc != pc; k++) {}
    if (k == dep_npc && dep_npc < 64) { dep_pc[dep_npc].pc = pc; dep_npc++; { static int a; if (!a++) atexit(dep_report); } }
    if (have && prev_fn == rec_fn && k < 64) {
        alt = cur; u32 changed_reg[64] = { 0 }; static u8 rq[0x400];
        for (int r = 1; r < 32; r++) if (memcmp(&pa.vf[r], &pb.vf[r], 16) && !memcmp(&cur.vf[r], &pa.vf[r], 16)) { alt.vf[r] = pb.vf[r]; changed_reg[r] = 1; }
        for (int r = 1; r < 16; r++) if (pa.vi[r] != pb.vi[r] && cur.vi[r] == pa.vi[r]) { alt.vi[r] = pb.vi[r]; changed_reg[32 + r] = 1; }
        memset(rq, 0, sizeof rq);
        for (int q = 0; q < 0x400; q++) if (memcmp(pa.mem + q * 16, pb.mem + q * 16, 16) && !memcmp(cur.mem + q * 16, pa.mem + q * 16, 16)) { memcpy(alt.mem + q * 16, pb.mem + q * 16, 16); rq[q] = 1; }
        vu_no_kick = 1;
        rec_fn(v, pc); snap_take(&real, v);
        snap_put(&alt, v); rec_fn(v, pc); snap_take(&altr, v);
        vu_no_kick = 0;
        int dep = 0, memdep = 0;
        for (int r = 1; r < 32; r++) if (memcmp(&real.vf[r], &altr.vf[r], 16)) {
            int untouched = changed_reg[r] && !memcmp(&real.vf[r], &cur.vf[r], 16) && !memcmp(&altr.vf[r], &alt.vf[r], 16);
            if (!untouched) { dep = 1; for (int s = 1; s < 64; s++) if (changed_reg[s]) dep_reg[s]++; break; }
        }
        for (int r = 1; r < 16 && !dep; r++) if (real.vi[r] != altr.vi[r]) {
            int untouched = changed_reg[32 + r] && real.vi[r] == cur.vi[r] && altr.vi[r] == alt.vi[r];
            if (!untouched) { dep = 1; for (int s = 1; s < 64; s++) if (changed_reg[s]) dep_reg[s]++; break; }
        }
        for (int q = 0; q < 0x400 && !dep; q++) if (memcmp(real.mem + q * 16, altr.mem + q * 16, 16)) {
            int untouched = rq[q] && !memcmp(real.mem + q * 16, cur.mem + q * 16, 16) && !memcmp(altr.mem + q * 16, alt.mem + q * 16, 16);
            if (!untouched) { dep = 1; memdep = 1; }
        }
        dep_runs++; dep_dep += dep; dep_memq += memdep; dep_pc[k].runs++; dep_pc[k].dep += dep;
        snap_put(&cur, v);
    }
    pb = cur;
    rec_fn(v, pc);           /* the real run, with its kicks */
    snap_take(&pa, v); have = 1; prev_fn = rec_fn;
}

/* debug, DEP_CHECK=2 SEG_START=<pc>[,<pc>..]: would segments that start at
 * those programs run right on their own? A run of a listed program starts a
 * segment: every register is "from before". Registers a run changes, and VU
 * memory qwords an UNPACK writes, become the segment's own; memory a run of an
 * earlier segment wrote stays "from before" (a worker would not have it). Each
 * run is repeated with everything "from before" set to random bits: any change
 * in what it computes means that start point is not safe. */
static u32 seg_starts[16]; static int nseg_starts;
static struct { u64 hash; u32 pc; u64 runs, dep, regdep, memdep; } sg[128]; static int nsg;
static void seg_report(void) {
    u64 r = 0, d = 0; for (int k = 0; k < nsg; k++) { r += sg[k].runs; d += sg[k].dep; }
    LOG("seg: %llu runs, %llu read state from an earlier segment\n", (unsigned long long)r, (unsigned long long)d);
    for (int k = 0; k < nsg; k++) LOG("seg:   %016llx %04x: %llu runs, %llu dependent (%llu registers, %llu memory)\n", (unsigned long long)sg[k].hash, sg[k].pc,
        (unsigned long long)sg[k].runs, (unsigned long long)sg[k].dep, (unsigned long long)sg[k].regdep, (unsigned long long)sg[k].memdep);
}
static u64 seg_rng = 0x9e3779b97f4a7c15ull;
static u32 seg_rand(void) { seg_rng ^= seg_rng << 13; seg_rng ^= seg_rng >> 7; seg_rng ^= seg_rng << 17; return (u32)seg_rng; }
static void seg_check(vu_t *v, u32 pc) {
    static vu1_snap last, cur, alt, real, altr; static int have, n_segs;
    static u8 rtaint[64]; static int mtaint[0x400];   /* mtaint: segment number of the run that last wrote the qword, 0 = unpack/none */
    if (!nseg_starts) { const char *e = getenv("SEG_START"); while (e && *e && nseg_starts < 16) { seg_starts[nseg_starts++] = (u32)strtoul(e, (char **)&e, 16); if (*e == ',') e++; }
                        atexit(seg_report); if (!nseg_starts) nseg_starts = -1; }
    snap_take(&cur, v);
    if (have) for (int q = 0; q < 0x400; q++) if (memcmp(cur.mem + q * 16, last.mem + q * 16, 16)) mtaint[q] = 0;   /* written by an UNPACK since */
    int start = 0; for (int s = 0; s < nseg_starts; s++) if (seg_starts[s] == pc) start = 1;
    static vu1_snap hist[4]; static int pred_lag = -1;
    if (pred_lag < 0) { const char *e = getenv("SEG_PRED"); pred_lag = e ? atoi(e) : 0; if (pred_lag > 4) pred_lag = 4; }
    if (start) { n_segs++; memset(rtaint, 1, sizeof rtaint); hist[n_segs & 3] = cur; }
    /* SEG_PRED=L: "from before" values are not random but those at the start of segment n-L+1 (L=1: exact, a check) */
    const vu1_snap *pr = pred_lag && n_segs > pred_lag ? &hist[(n_segs - pred_lag + 1) & 3] : 0;
    int k; for (k = 0; k < nsg && !(sg[k].hash == vu1_code_hash && sg[k].pc == pc); k++) {}
    if (k == nsg && nsg < 128) { sg[nsg].hash = vu1_code_hash; sg[nsg].pc = pc; nsg++; }
    if (n_segs && k < 128) {
        alt = cur; int any = 0;
        for (int r = 1; r < 32; r++) if (rtaint[r]) { for (int c = 0; c < 4; c++) alt.vf[r].u[c] = pr ? pr->vf[r].u[c] : seg_rand(); any = 1; }
        for (int r = 1; r < 16; r++) if (rtaint[32 + r]) { alt.vi[r] = pr ? pr->vi[r] : seg_rand() & 0xffff; any = 1; }
        int anym = 0;
        for (int q = 0; q < 0x400; q++) if (mtaint[q] && mtaint[q] != n_segs) { if (pr) memcpy(alt.mem + q * 16, pr->mem + q * 16, 16); else for (int c = 0; c < 16; c += 4) { u32 x = seg_rand(); memcpy(alt.mem + q * 16 + c, &x, 4); } anym = 1; }
        if (any || anym) {
            vu_no_kick = 1;
            rec_fn(v, pc); snap_take(&real, v);
            snap_put(&alt, v); rec_fn(v, pc); snap_take(&altr, v);
            vu_no_kick = 0;
            int rd = 0, md = 0;
            for (int r = 1; r < 32 && !rd; r++) if (memcmp(&real.vf[r], &altr.vf[r], 16))
                if (!(rtaint[r] && !memcmp(&real.vf[r], &cur.vf[r], 16) && !memcmp(&altr.vf[r], &alt.vf[r], 16))) rd = 1;
            for (int r = 1; r < 16 && !rd; r++) if (real.vi[r] != altr.vi[r])
                if (!(rtaint[32 + r] && real.vi[r] == cur.vi[r] && altr.vi[r] == alt.vi[r])) rd = 1;
            for (int q = 0; q < 0x400 && !rd && !md; q++) if (memcmp(real.mem + q * 16, altr.mem + q * 16, 16)) {
                int was = mtaint[q] && mtaint[q] != n_segs;
                if (!(was && !memcmp(real.mem + q * 16, cur.mem + q * 16, 16) && !memcmp(altr.mem + q * 16, alt.mem + q * 16, 16))) md = 1;
            }
            sg[k].dep += rd || md; sg[k].regdep += rd; sg[k].memdep += md;
            if (rd) {   /* which registers: one at a time (the alternative value only in that one) */
                static u64 regc[128][48];
                static int rep; if (!rep++) atexit(seg_report);
                for (int r = 1; r < 48; r++) {
                    if (r < 32 ? !rtaint[r] : (r >= 33 && !rtaint[r])) continue;
                    if (r == 32) continue;
                    static vu1_snap one, oner; one = cur;
                    if (r < 32) one.vf[r] = alt.vf[r]; else one.vi[r - 32] = alt.vi[r - 32];
                    if (r < 32 ? !memcmp(&one.vf[r], &cur.vf[r], 16) : one.vi[r - 32] == cur.vi[r - 32]) continue;
                    snap_put(&one, v); vu_no_kick = 1; rec_fn(v, pc); vu_no_kick = 0; snap_take(&oner, v);
                    int diff = 0;
                    for (int x = 1; x < 32 && !diff; x++) if (memcmp(&real.vf[x], &oner.vf[x], 16) && !(x == r && !memcmp(&real.vf[x], &cur.vf[x], 16))) diff = 1;
                    for (int x = 1; x < 16 && !diff; x++) if (real.vi[x] != oner.vi[x] && !(x + 32 == r && real.vi[x] == cur.vi[x])) diff = 1;
                    for (int p = 0; p < 0x400 && !diff; p++) if (memcmp(real.mem + p * 16, oner.mem + p * 16, 16)) diff = 1;
                    if (diff && regc[k][r]++ < 3) LOG("seg: %04x (%016llx) reads %s%d from before the segment: %08x%08x%08x%08x real, %08x%08x%08x%08x predicted\n", pc, (unsigned long long)vu1_code_hash,
                        r < 32 ? "vf" : "vi", r & 31,
                        r < 32 ? cur.vf[r].u[0] : cur.vi[r - 32], r < 32 ? cur.vf[r].u[1] : 0, r < 32 ? cur.vf[r].u[2] : 0, r < 32 ? cur.vf[r].u[3] : 0,
                        r < 32 ? alt.vf[r].u[0] : alt.vi[r - 32], r < 32 ? alt.vf[r].u[1] : 0, r < 32 ? alt.vf[r].u[2] : 0, r < 32 ? alt.vf[r].u[3] : 0);
                }
            }
            if (md && !rd && !pr) {   /* which qwords: one at a time, for the first few of each program */
                static int shown[128]; if (shown[k]++ < 2) {
                    LOG("seg: %04x (%016llx) reads qwords an earlier segment's run wrote:", pc, (unsigned long long)vu1_code_hash);
                    int nshow = 0;
                    for (int q = 0; q < 0x400 && nshow < 24; q++) if (mtaint[q] && mtaint[q] != n_segs) {
                        static vu1_snap one, oner; one = cur;
                        for (int c = 0; c < 16; c += 4) { u32 x = seg_rand(); memcpy(one.mem + q * 16 + c, &x, 4); }
                        snap_put(&one, v); vu_no_kick = 1; rec_fn(v, pc); vu_no_kick = 0; snap_take(&oner, v);
                        int diff = 0;
                        for (int r = 1; r < 32 && !diff; r++) if (memcmp(&real.vf[r], &oner.vf[r], 16)) diff = 1;
                        for (int r = 1; r < 16 && !diff; r++) if (real.vi[r] != oner.vi[r]) diff = 1;
                        for (int p = 0; p < 0x400 && !diff; p++) if (p != q && memcmp(real.mem + p * 16, oner.mem + p * 16, 16)) diff = 1;
                        if (diff) { LOG(" %03x", q); nshow++; }
                    }
                    LOG(" (segment %d)\n", n_segs);
                }
            }
            snap_put(&cur, v);
        }
        sg[k].runs++;
    }
    rec_fn(v, pc);           /* the real run, with its kicks */
    snap_take(&last, v); have = 1;
    for (int r = 1; r < 32; r++) if (memcmp(&last.vf[r], &cur.vf[r], 16)) rtaint[r] = 0;
    for (int r = 1; r < 16; r++) if (last.vi[r] != cur.vi[r]) rtaint[32 + r] = 0;
    for (int q = 0; q < 0x400; q++) if (memcmp(last.mem + q * 16, cur.mem + q * 16, 16)) mtaint[q] = n_segs ? n_segs : 1;
}

/* VU_BENCH=<frame>[:runs]: capture the state before each of the next runs
 * (default 3000, about one stage frame) from that frame on, then replay them
 * all 15 times (no GIF output) and print the fastest pass; then exit. A fixed
 * workload on one thread, for comparing VU1 code changes. */
static u32 *bench_real; static int bench_n;   /* pairs each captured run took for real (vu1_run_compiled) */
static void vu_bench(vu_t *v, u32 pc) {
    static int init, cap, n; static u64 at = ~0ull; static vu1_snap *st; static u32 *pcs; static void (**fns)(vu_t *, u32);
    if (!init) { init = 1; const char *e = getenv("VU_BENCH"); if (e) { at = strtoull(e, (char **)&e, 10); cap = *e == ':' ? atoi(e + 1) : 3000;
        if (cap < 1 || cap > 100000) cap = 3000;
        st = malloc(sizeof *st * cap); pcs = malloc(4 * cap); fns = malloc(sizeof *fns * cap); bench_real = calloc(cap + 1, 4);   /* NOLINT(clang-analyzer-optin.taint.TaintedAlloc): cap is bounded above */
        if (!st || !pcs || !fns || !bench_real) { LOG("vu: out of memory for VU_BENCH\n"); exit(1); } } }
    if (g_frame < at || !st) return;
    if (n < cap) { snap_take(&st[n], v); pcs[n] = pc; fns[n] = rec_fn; n++; bench_n = n; return; }
    int bad = 0; static u8 skip[100000];
    u64 best = ~0ull, pairs = 0;
    for (int rep = 0; rep < 15; rep++) {
        u64 t = 0; pairs = 0;
        vu_no_kick = 1;
        for (int i = 0; i < n; i++) {
            if (skip[i]) continue;
            snap_put(&st[i], v); u32 k0 = v->tick; u64 t0 = __rdtsc(); fns[i](v, pcs[i]); u64 dt = __rdtsc() - t0; u32 np = (u32)(v->tick - k0);
            if (rep == 0 && np != bench_real[i]) { skip[i] = 1; bad++; continue; }   /* replays differently (VIF/kick state): left out */
            t += dt; pairs += np;
        }
        vu_no_kick = 0;
        if (t < best) best = t;
    }
    LOG("vu-bench: %d runs (%d left out) from frame %llu, %llu pairs: best pass %.2f M TSC ticks, %.2f per pair\n", n, bad, (unsigned long long)at, (unsigned long long)pairs, best / 1e6, (double)best / pairs);
    exit(0);
}

static void vu1_run_compiled(vu_t *v, u32 pc) {
    if (rec_mode < 0) rec_mode = getenv("VU_INTERP") ? 0 : getenv("VU_CHECK") ? 2 : 1;
    if (rec_gen != vu1_code_gen || !rec_fn) {
        if (rec_gen != vu1_code_gen) {
            rec_gen = vu1_code_gen; rec_fn = 0;
            /* The game swaps VU1 programs about 8 times a frame: report each program once. */
            static u64 told[64]; static int ntold; int k, seen = 0;
            for (k = 0; vu1_rec_table[k].fn; k++) if (vu1_rec_table[k].hash == vu1_code_hash) rec_fn = vu1_rec_table[k].fn;
            for (k = 0; k < ntold; k++) if (told[k] == vu1_code_hash) seen = 1;
            if (rec_mode && !seen && ntold < 64) {
                told[ntold++] = vu1_code_hash;
                LOG("vu: VU1 code %016llx %s\n", (unsigned long long)vu1_code_hash, rec_fn ? "runs recompiled" : "not recompiled, interpreting");
            }
        }
    }
    if (!rec_mode || !rec_fn || g_flag_lat != 4 || g_clip_lat != 4) { vu_interp(v, pc, 1); return; }   /* compiled with both delays 4 */
    n_rec_runs++;
    if (rec_mode == 2) {
        static vu1_snap before, ref, got;
        snap_take(&before, v);
        vu_no_kick = 1; vu_interp(v, pc, 1); vu_no_kick = 0;
        snap_take(&ref, v);
        snap_put(&before, v);
        rec_fn(v, pc);
        snap_take(&got, v);
        n_check_runs++;
        char why[96];
        if (snap_diff(&ref, &got, why, sizeof why)) {
            if (n_check_bad++ < 20) LOG("vu: VU_CHECK mismatch at entry %04x (frame %llu): %s\n", pc, (unsigned long long)g_frame, why);
        }
        return;
    }
    { static int bon = -1; if (bon < 0) bon = getenv("VU_BENCH") != 0; if (bon) vu_bench(v, pc); }
    if (dep_on < 0) { const char *e = getenv("DEP_CHECK"); dep_on = e ? atoi(e) : 0; }
    if (dep_on == 1) { dep_check(v, pc); return; }
    if (dep_on == 2) { seg_check(v, pc); return; }
    { u32 k0 = v->tick; rec_fn(v, pc); if (bench_real && bench_n && !bench_real[bench_n - 1]) bench_real[bench_n - 1] = (u32)(v->tick - k0); }
}

/* VU0 (EE thread): the same with its own program table. The code is looked up again
 * after an MPG that changed it (vu0_code_gen, vif.c). VU_INTERP and VU_CHECK cover VU0 too.
 * shortcut: a direct EE store to VU0 micro memory is seen only at the next frame. Tenchu has
 * none (it uploads by VIF0); compare on every run for a game that does. */
u32 vu0_code_gen = 1;
static u64 n_rec0_runs, n_check0_runs, n_check0_bad;
static void vu0_run_compiled(vu_t *v, u32 pc) {
    static int mode = -1; static u32 gen; static u64 frame; static u8 code[0x1000]; static void (*fn)(vu_t *, u32);
    if (mode < 0) {   /* compiled for both delays 4 and no FMAC stalls; read once: FLAG_LAT_PROG changes g_flag_lat on the VU1 thread */
        const char *e = getenv("VU_STALL");
        mode = getenv("VU_INTERP") || (e && *e == '1') || g_flag_lat != 4 || g_clip_lat != 4 ? 0 : getenv("VU_CHECK") ? 2 : 1;
    }
    if (mode && (gen != vu0_code_gen || (frame != g_frame && memcmp(code, vu0_code, sizeof code)))) {
        memcpy(code, vu0_code, sizeof code); vu0_code_hash = hash_mem(code, sizeof code); fn = 0;
        for (int k = 0; vu0_rec_table[k].fn; k++) if (vu0_rec_table[k].hash == vu0_code_hash) fn = vu0_rec_table[k].fn;
        static int told; if (told < 8) { told++; LOG("vu: VU0 code %016llx %s\n", (unsigned long long)vu0_code_hash, fn ? "runs recompiled" : "not recompiled, interpreting"); }
    }
    gen = vu0_code_gen; frame = g_frame;
    if (!mode || !fn) { vu_interp(v, pc, 0); return; }
    n_rec0_runs++;
    if (mode == 1) { fn(v, pc); return; }
    static vu1_snap before, ref, got; char why[160] = "";
    snap_take(&before, v); vu_interp(v, pc, 0); snap_take(&ref, v);
    snap_put(&before, v); fn(v, pc); clip_flush(v); snap_take(&got, v);   /* the interpreter flushes too; vu_run's own flush then finds nothing */
    n_check0_runs++;
    int bad = snap_diff(&ref, &got, why, sizeof why);
    if (!bad && (ref.vi[16] != got.vi[16] || ref.vi[17] != got.vi[17] || ref.status != got.status || ref.mac != got.mac || ref.fl_n != got.fl_n || ref.tick != got.tick)) { bad = 1;
        snprintf(why, sizeof why, "status %x vs %x, mac %x vs %x, vi16 %x vs %x, vi17 %x vs %x, tick %x vs %x", ref.status, got.status, ref.mac, got.mac, ref.vi[16], got.vi[16], ref.vi[17], got.vi[17], ref.tick, got.tick); }
    if (bad && n_check0_bad++ < 20) LOG("vu: VU_CHECK mismatch in VU0 at entry %04x (frame %llu): %s\n", pc, (unsigned long long)g_frame, why);
}

/* ---- run --------------------------------------------------------------------------- */
static u32 vu1_prog_pc;   /* debug: start of the VU1 program now running (MSCNT keeps the last one) */
static void vu_run(int n, u32 pc) {
    vu_setup();
    vu_t *v = &VU[n];
    if (n == 1 && pc != 0xffffffffu) vu1_prog_pc = pc;
    {   /* debug: RUN_SEQ=<frame>: the VU1 runs of that frame in order (code hash low bits, pc) */
        static int init; static u64 at = ~0ull; if (!init) { init = 1; const char *e = getenv("RUN_SEQ"); if (e) at = strtoull(e, 0, 10); }
        if (n == 1 && g_frame == at) LOG("run %04x %04x\n", (unsigned)(vu1_code_hash & 0xffff), pc);
    }
    v->status = VIP(v)[16] & 0xfff; v->mac = VIP(v)[17] & 0xffff;
    if (pc != 0xffffffffu) v->pl->fl_n = 0;   /* a new program starts with no flag updates in flight */
    if (pc == 0xffffffffu) pc = v->tpc;
    {   /* debug: FLAG_LAT_PROG=<hex pc>: the FLAG_LAT delay only in that VU1 program */
        static int init; static u32 only = ~0u; static int lat;
        if (!init) { init = 1; const char *e = getenv("FLAG_LAT_PROG"); if (e) { only = (u32)strtoul(e, 0, 16); lat = g_flag_lat; } }
        if (only != ~0u && n == 1) g_flag_lat = vu1_prog_pc == only ? lat : 0;
    }
    v->runs++;
    /* FTZ + DAZ while VU code runs: denormals are zero, as on the VU (fx4r relies on it) */
    unsigned csr = _mm_getcsr(); _mm_setcsr(csr | 0x8040);
    if (n == 1) {
        u64 t0 = __rdtsc(); u32 k0 = v->tick;
        vu1_code_check(pc & 0x3ff8); vu1_run_compiled(v, pc);
        extern u64 g_vu1_tsc, g_vu1_tsc_runs, g_vu1_tsc_pairs; extern int g_vu1_tsc_on;
        if (g_vu1_tsc_on) { g_vu1_tsc += __rdtsc() - t0; g_vu1_tsc_runs++; g_vu1_tsc_pairs += (u32)(v->tick - k0); }
    }
    else vu0_run_compiled(v, pc);
    _mm_setcsr(csr);
    if (n == 1 && vu1_kick_pend) vu1_kick_now();   /* a kick in the program's last pairs */
    VIP(v)[16] = v->status; VIP(v)[17] = v->mac;
    clip_flush(v);
    if (v->q_wait) { QP(v)->u = v->q_pend; v->q_wait = 0; }
    if (v->p_wait) { v->p = v->p_pend; v->p_wait = 0; }
}

/* FMAC stalls (interpreter): an upper op reading a VF register or ACC written by
 * an FMAC op less than 4 cycles earlier waits, and the Q/P/clip/flag pipelines
 * move on during the wait. Flag reads are timed in cycles on hardware: WRC's
 * clipper (program 0x408) reads sign flags a fixed number of cycles after
 * chained FMAC ops that stall. VU_STALL=0: no stalls (pairs = cycles). */
static u64 vu_cyc[2], vu_rdy[2][33][4];   /* per register and field (0 = x); [32] is ACC */
static int vu_stall_on = -1;
/* the fields (dest order: 8 x, 4 y, 2 z, 1 w) an upper op reads from fs, ft and ACC.
   The hardware stalls only when a field it reads is still in flight, so
   `msubx.y vf21` then `addx.w vf0, vf21` does not stall (WRC's clipper). */
static inline void upper_reads(u32 hi, int *fsm, int *ftm, int *accm) {
    u32 fn = hi & 63, d = (hi >> 21) & 15, bc = 8u >> (hi & 3);
    *fsm = *ftm = *accm = 0;
    if (fn < 0x3c) {
        *fsm = d;
        if (fn < 0x1c) *ftm = bc;
        else if (fn >= 0x28) *ftm = d;
        if ((fn >= 0x08 && fn <= 0x0f) || fn == 0x21 || fn == 0x23 || fn == 0x25 || fn == 0x27 || fn == 0x29 || fn == 0x2d) *accm = d;
        if (fn == 0x2e) *fsm = *ftm = *accm = 14;      /* OPMSUB */
        return;
    }
    u32 op = ((hi >> 4) & 0x7c) | (hi & 3);
    if (op == 0x2f) return;                             /* NOP */
    *fsm = d;
    if (op < 0x10 || (op >= 0x18 && op <= 0x1b)) *ftm = bc;
    else if (op >= 0x28 && op <= 0x2d) *ftm = d;
    if (op == 0x1f) { *fsm = 14; *ftm = 1; }            /* CLIP: fs xyz, ft w */
    if (op == 0x2e) *fsm = *ftm = 14;                   /* OPMULA */
    if ((op >= 0x08 && op <= 0x0f) || op == 0x21 || op == 0x23 || op == 0x25 || op == 0x27 || op == 0x29 || op == 0x2d) *accm = d;
}
/* the VF register and fields a lower op reads (FMAC results stall it too); 0 = none */
static inline int lower_reads(u32 lo, int *m) {
    int op = lo >> 25, d = (lo >> 21) & 15, is = (lo >> 11) & 31, it = (lo >> 16) & 31;
    int fsf = 8 >> ((lo >> 21) & 3), ftf = 8 >> ((lo >> 23) & 3);
    *m = 0;
    if (op == 0x01) { *m = d; return is; }              /* SQ */
    if (op != 0x40 || (lo & 63) < 0x3c) return 0;
    int x = ((lo >> 4) & 0x7c) | (lo & 3);
    switch (x) {
    case 0x30: case 0x35: case 0x37: *m = d; return is; /* MOVE SQI SQD */
    case 0x31: *m = 15; return is;                      /* MR32 */
    case 0x38: case 0x3a: *m = fsf; return is;          /* DIV RSQRT: fs (ft below) */
    case 0x39: *m = ftf; return it;                     /* SQRT */
    case 0x3c: case 0x42: case 0x43: case 0x78: case 0x79: case 0x7a: case 0x7c: case 0x7d: case 0x7e: *m = fsf; return is;
    case 0x70: case 0x71: case 0x72: case 0x73: *m = 14; return is;
    case 0x74: *m = 12; return is;
    case 0x75: *m = 10; return is;
    case 0x76: *m = 15; return is;
    }
    return 0;
}
static inline u64 need_of(u64 r[4], int m, u64 need) {
    for (int c = 0; c < 4; c++) if ((m & (8 >> c)) && r[c] > need) need = r[c];
    return need;
}
static inline void vu_pipe_cycle(vu_t *v) {   /* one cycle of the Q/P/clip/flag pipelines */
    clip_tick(v);
    if (v->q_wait && --v->q_wait == 0) QP(v)->u = v->q_pend;
    if (v->p_wait && --v->p_wait == 0) v->p = v->p_pend;
}

/* the interpreter loop; recompiled code also enters it mid-program (ea/bp/bt) */
static void vu_interp_state(vu_t *v, u32 pc, int n, int end_after, int branch_pending, u32 branch_to) {
    u32 start_pc = pc; u64 guard;
    if (vu_stall_on < 0) { const char *e = getenv("VU_STALL"); vu_stall_on = e && *e == '1'; if (vu_stall_on) LOG("vu: FMAC stall model on (VU_STALL=1)\n"); }   /* off by default until confirmed */
    int ui = v == &VU[1];
    u64 (*rdy)[4] = vu_rdy[ui], cyc = vu_cyc[ui];
    for (guard = 0; guard < 50000000; guard++) {
        pc &= v->cmask & ~7u;
        u32 lo, hi;
        memcpy(&lo, v->code + pc, 4); memcpy(&hi, v->code + pc + 4, 4);
        v->pairs++;
        if (vu_stall_on) {   /* wait for the fields the pair's ops read */
            int fs = (hi >> 11) & 31, ft = (hi >> 16) & 31, fsm, ftm, accm;
            upper_reads(hi, &fsm, &ftm, &accm);
            u64 need = 0;
            if (fs) need = need_of(rdy[fs], fsm, need);
            if (ft) need = need_of(rdy[ft], ftm, need);
            if (accm) need = need_of(rdy[32], accm, need);
            if (!(hi & 0x80000000u)) {
                int lm, lr = lower_reads(lo, &lm);
                if (lr) need = need_of(rdy[lr], lm, need);
                int lx = ((lo >> 4) & 0x7c) | (lo & 3), lt = (lo >> 16) & 31;
                if ((lo >> 25) == 0x40 && (lo & 63) >= 0x3c && (lx == 0x38 || lx == 0x3a) && lt)
                    need = need_of(rdy[lt], 8 >> ((lo >> 23) & 3), need);   /* DIV/RSQRT ft */
            }
            while (cyc < need) { vu_pipe_cycle(v); cyc++; }
        }
        upres up;
        cyc += (u64)pre_wait(v, hi, lo, !!ui); upper(v, hi, &up, 0);
        u32 target = 0; int br = 0;
        if (hi & 0x80000000u) { IP(v)->u = lo; }               /* I bit: lower word is the I constant */
        else br = lower(v, lo, pc, &target, n);
        upper_commit(v, &up);
        {   /* debug: VU_TRACE=<frame>:<hex pc>[:pairs] logs the pairs from the first time VU1 reaches pc at or after frame */
            static int init, init2, left; static u64 tf; static u32 tpc; static int tn = 600;
            if (!init) { init = 1; const char *e = getenv("VU_TRACE");
                if (e) { tf = strtoull(e, 0, 10); const char *c = strchr(e, ':'); tpc = c ? (u32)strtoul(c + 1, 0, 16) : 0; c = c ? strchr(c + 1, ':') : 0; if (c) tn = atoi(c + 1); } else tf = ~0ull; }
            static u32 tprog = ~1u;
            if (tprog == ~1u) { const char *e = getenv("VU_TRACE_PROG"); tprog = e ? (u32)strtoul(e, 0, 16) : ~0u; }
            if (ui && tf != ~0ull && g_frame >= tf && pc == tpc && !left && (tprog == ~0u || vu1_prog_pc == tprog)) { left = tn; tf = ~0ull; LOG("vu-trace: from %04x, program %04x, frame %llu\n", pc, vu1_prog_pc, (unsigned long long)g_frame); }
            if (!init2) { init2 = 1; vu_ring_on = getenv("VU_RING") != 0; }
            if (ui && left > 0 && (!vu_ring_on || tprog == ~0u || vu1_prog_pc == tprog)) {
                left--;
                char b[256]; int k = snprintf(b, sizeof b, "vu-trace %04x %08x %08x", pc, hi, lo);
                if ((up.kind == 1 || up.kind == 3) && up.reg) { vf128 r = VFP(v)[up.reg]; k += snprintf(b + k, sizeof b - k, " vf%d=%g,%g,%g,%g", up.reg, r.f[0], r.f[1], r.f[2], r.f[3]); }
                else if (up.kind == 2) { vf128 r = *ACCP(v); k += snprintf(b + k, sizeof b - k, " acc=%g,%g,%g,%g", r.f[0], r.f[1], r.f[2], r.f[3]); }
                int lit = (lo >> 16) & 31;
                if (!(hi & 0x80000000u) && (lo >> 25) == 0x00 && lit) { vf128 r = VFP(v)[lit]; k += snprintf(b + k, sizeof b - k, " lq vf%d=%g,%g,%g,%g", lit, r.f[0], r.f[1], r.f[2], r.f[3]); }
                k += snprintf(b + k, sizeof b - k, " q=%g st=%03x vi1-15", QP(v)->f, v->status & 0xfff);
                for (int r = 1; r < 16 && k < (int)sizeof b - 6; r++) k += snprintf(b + k, sizeof b - k, " %x", VIP(v)[r] & 0xffff);
                if (vu_ring_on) { snprintf(vu_ring[vu_ring_at % VU_RING_N], sizeof vu_ring[0], "%s", b); vu_ring_at++; left = 1; }   /* ring: no end */
                else LOG("%s\n", b);
            }
        }
        if (vu_stall_on) {
            int r = up.kind == 1 || up.kind == 3 ? up.reg : up.kind == 2 ? 32 : 0;
            if (r) for (int c = 0; c < 4; c++) if (up.dest & (8 >> c)) rdy[r][c] = cyc + 4;
        }
        cyc++;
        vu_pipe_cycle(v);
        VIP(v)[0] = 0;
        u32 next = pc + 8;
        if (branch_pending) { next = branch_to; branch_pending = 0; }
        if (br) { branch_to = target; branch_pending = 1; }
        if (end_after == 0) { v->tpc = next; clip_flush(v); break; }
        if (end_after > 0) end_after--;
        if (hi & 0x40000000u) end_after = 0;                   /* E bit: one more pair */
        pc = next;
    }
    vu_cyc[ui] = cyc;
    if (guard >= 50000000) {   /* runaway program: say where it started and where it loops */
        static int logged; if (logged++ < 20)
            LOG("vu%d: program from %04x ran 50M pairs without an E bit, stopped at %04x (vi1-4 %04x %04x %04x %04x)\n",
                v == &VU[1], start_pc, pc, v->vi[1], v->vi[2], v->vi[3], v->vi[4]);
        v->tpc = pc;
    }
}

volatile unsigned g_vu1_starts;   /* main.c ws_sync: VU1 runs only while Tenchu draws 3D */
void vu1_start(u32 pc) { g_vu1_starts++; vu_run(1, pc); }
/* MAC/status flags reach FSAND & co 4 pairs after the op (FLAG_LAT=0: at once, the
   old behaviour). WRC's culling and clip decisions read them exactly 4 pairs on.
   With the delay every flag update is kept, also in recompiled code (its flag
   liveness analysis assumes flags at once). */
int g_clip_lat = 4, g_flag_lat = 4;
void vu_init(void) {
    const char *e = getenv("CLIP_LAT");
    if (e) { g_clip_lat = atoi(e); LOG("vu: clip flag delay %d pairs (CLIP_LAT)\n", g_clip_lat); }
    e = getenv("FLAG_LAT");
    if (e) { g_flag_lat = atoi(e); LOG("vu: MAC/status flag delay %d pairs (FLAG_LAT)\n", g_flag_lat); }
    e = getenv("KICK_DELAY");
    if (e) { vu1_kick_delay = atoi(e); LOG("vu: XGKICK packets read one qword per %d pairs (KICK_DELAY, 0 = at once)\n", vu1_kick_delay); }
    vu_setup();
}
void vu_micro_run(int vu, u32 pc) { vu_run(vu ? 1 : 0, pc); }

void vu_stats(void) {
    LOG("vu: vu0 %llu runs %llu pairs, vu1 %llu runs %llu interpreted pairs\n", (unsigned long long)VU[0].runs,
        (unsigned long long)VU[0].pairs, (unsigned long long)VU[1].runs, (unsigned long long)VU[1].pairs);
    LOG("vu: vu1 %llu recompiled runs, %llu checked, %llu mismatches\n", (unsigned long long)n_rec_runs,
        (unsigned long long)n_check_runs, (unsigned long long)n_check_bad);
    LOG("vu: vu0 %llu recompiled runs, %llu interpreted, %llu checked, %llu mismatches\n", (unsigned long long)n_rec0_runs,
        (unsigned long long)n_rec0_fallback, (unsigned long long)n_check0_runs, (unsigned long long)n_check0_bad);
    if (n_rec_fallback) LOG("vu: vu1 %llu jumps to pairs that were not recompiled (interpreted)\n", (unsigned long long)n_rec_fallback);
}
