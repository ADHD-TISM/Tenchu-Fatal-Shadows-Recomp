/* Self-check of the compiled VU programs without the game: random registers and memory,
 * every snapshot in gen_vu/ from every entry, compiled against the interpreter (VU_CHECK).
 *   clang -O2 -fno-strict-aliasing -fwrapv -Iruntime -Igen -Igen_vu tools/vutest.c runtime/vu.c gen_vu/vu*_rec_*.c -o build/vutest.exe
 *   build/vutest.exe <runs per entry> gen_vu/vu*.bin          exit 0: no difference, all compiled */
#include "rt.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
ee_state ee; u64 g_frame; int g_log_gs;
u8 vu0_mem[0x1000], vu0_code[0x1000], vu1_mem[0x4000], vu1_code[0x4000];
u64 g_vu1_tsc, g_vu1_tsc_runs, g_vu1_tsc_pairs; int g_vu1_tsc_on;
extern u32 vu0_code_gen, vu1_code_gen; extern vf128 vu1_vf[32], vu1_acc; extern u32 vu1_vi[32];
void gif_transfer(const u8 *q, u32 n, int p) { (void)q; (void)n; (void)p; }
u32 vif1_top_value(void) { return 0x100; } u32 vif1_itop_value(void) { return 4; } u32 vif0_itop_value(void) { return 4; }
void vu_micro_run(int vu, u32 pc); void vu1_start(u32 pc); void vu_init(void); void vu_stats(void);
static int bad, runaway, n_runaway;
void rt_log(const char *f, ...) { char b[1024]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a);
    if (strstr(b, "50M pairs")) { runaway = 1; n_runaway++; return; }                  /* random data looped forever: not comparable */
    if (runaway && strstr(b, "mismatch")) { runaway = 0; return; }
    if (strstr(b, "mismatch in") || strstr(b, "mismatch at") || strstr(b, "not ")) bad++;
    if (strstr(b, "snapshot")) return;
    fputs(b, stdout); }
static u64 s = 88172645463325252ull;
static u32 rnd(void) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (u32)(s >> 16); }
static u32 word(void) {   /* a float of ordinary size whose low 16 bits are a small count; some 0, inf, NaN, denormal */
    u32 r = rnd();
    if (r % 50 == 0) { static const u32 odd[] = { 0, 0x80000000u, 0x7f800000u, 0xff800000u, 0x7fc00001u, 0x00000001u, 0x7f7fffffu, 0x80000003u }; return odd[rnd() & 7]; }
    return (r & 0x80000000u) | (0x3a000000u + (rnd() % 0x0c00u << 16)) | (rnd() % 6);
}
int main(int argc, char **argv) {
    setvbuf(stdout, 0, _IONBF, 0);
    int runs = argc > 1 ? atoi(argv[1]) : 100; long n = 0;
    _putenv("VU_CHECK=1"); vu_init();
    for (int a = 2; a < argc; a++) {
        const char *base = strrchr(argv[a], '/'); base = base ? base + 1 : argv[a];
        int unit = base[2] - '0'; char pcs[512]; snprintf(pcs, sizeof pcs, "%.*s.pcs", (int)strlen(argv[a]) - 4, argv[a]);
        FILE *f = fopen(argv[a], "rb"); if (!f) return 2;
        if (fread(unit ? vu1_code : vu0_code, 1, unit ? 0x4000 : 0x1000, f) == 0) return 2;
        fclose(f); if (unit) vu1_code_gen++; else vu0_code_gen++;
        unsigned pc; if (!(f = fopen(pcs, "r"))) return 2;
        while (fscanf(f, "%x", &pc) == 1) {
            if (unit == 0 && pc == 0x570) continue;   /* a subroutine, not a start: no E bit after its JR */
            for (int k = 0; k < runs; k++, n++) {
                vf128 *vf = unit ? vu1_vf : ee.vf; u32 *vi = unit ? vu1_vi : ee.vi;
                for (int r = 1; r < 32; r++) for (int c = 0; c < 4; c++) vf[r].u[c] = word();
                for (int c = 0; c < 4; c++) { if (unit) vu1_acc.u[c] = word(); else ee.vacc.u[c] = word(); }
                vf[0].u[0] = vf[0].u[1] = vf[0].u[2] = 0; vf[0].f[3] = 1;
                for (int r = 1; r < 16; r++) vi[r] = rnd() % 5 ? rnd() % 8 : rnd() & 0x3ff;
                vi[16] = rnd() & 0xfff; vi[17] = rnd() & 0xffff; vi[18] = rnd() & 0xffffff; vi[20] = rnd() & 0x7fffff;
                u32 *m = (u32 *)(unit ? vu1_mem : vu0_mem); for (int w = 0; w < (unit ? 0x1000 : 0x400); w++) m[w] = word();
                g_frame++; runaway = 0; if (unit) vu1_start(pc); else vu_micro_run(0, pc);
            }
        }
        fclose(f);
    }
    vu_stats(); printf("vutest: %ld runs, %d endless ones not compared, %d complaints\n", n, n_runaway, bad); return bad != 0 || n == 0;
}
