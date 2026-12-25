/* Entry point: load the ELF image into EE RAM and run the recompiled code. */
#include "rt.h"
#include "config.h"
#include <stdlib.h>
#include <math.h>
#include <windows.h>
#include <io.h>
#include <stdarg.h>

ee_state ee;
int g_log_sys, g_log_io, g_turbo;
static u64 max_frames;

static const char *elf_name = "SLUS_211.29";

static int show_window = 1;

/* The game reached EE code the recompiler did not generate. In a windowed run
 * say so on screen instead of just vanishing. */
static void missing_code(u32 addr, const char *what) {
    FILE *m = fopen("missing_entries.txt", "a");
    if (m) { fprintf(m, "%08x\n", addr); fclose(m); }
    if (show_window) {
        char msg[2048], cwd[4 * MAX_PATH] = "";   /* UTF-8 paths: up to 3 bytes a letter */
        GetCurrentDirectoryA(sizeof cwd, cwd);
        snprintf(msg, sizeof msg, "The game %s %08x, which was not recompiled, and has to stop.\n\n"
                 "The address was added to %s\\missing_entries.txt. Please report it. (Developers: add it "
                 "to tenchurecomp\\extra_ee.txt and build again; the game then gets past this point.)", what, addr, cwd);
        MessageBoxA(NULL, msg, "Tenchu: missing code", MB_OK | MB_ICONERROR);
    }
    exit(3);
}

/* ---- crashes --------------------------------------------------------------------------
 * An unhandled exception (any thread) is logged with where it happened, and three files go
 * into the game folder, kept on this PC (nothing is sent): tenchu_crash.txt (version, time,
 * the error and where), a small minidump tenchu_crash.dmp (MiniDumpNormal: the threads'
 * stacks; written as .part, renamed when complete) and tenchu_crash.ini (a copy of the
 * settings). A window run says so in a message box. CRASH_TEST=<frame> raises an access
 * violation at that frame (to check this path). From Mat Hoffman 2 and BMX 2's crash
 * reports, on Tenchu's layout (files next to tenchu.log). */
typedef BOOL (WINAPI *minidump_fn)(HANDLE, DWORD, HANDLE, int, void *, void *, void *);
/* set by crash_install: the filter takes no CRT stream lock (another thread may
   have crashed holding it) and loads no DLL (the loader lock) (Codex) */
static HANDLE crash_log_h = INVALID_HANDLE_VALUE;
static minidump_fn crash_md;
static const char *crash_log_name = "the log";
static HANDLE crash_txt = INVALID_HANDLE_VALUE;   /* tenchu_crash.txt while the filter writes it */
static int crash_txt_ok = 1;                       /* every line of it written whole */
static void crash_log(const char *fmt, ...) {      /* the same line into the log and tenchu_crash.txt */
    char b[512]; va_list ap; va_start(ap, fmt); int n = vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    if (n < 0) return; if (n >= (int)sizeof b) n = (int)sizeof b - 1;
    DWORD w; if (crash_log_h != INVALID_HANDLE_VALUE) WriteFile(crash_log_h, b, (DWORD)n, &w, NULL);
    if (crash_txt != INVALID_HANDLE_VALUE && !(WriteFile(crash_txt, b, (DWORD)n, &w, NULL) && w == (DWORD)n)) crash_txt_ok = 0;
}
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep);
static void crash_install(int log_is_file) {
    crash_log_h = (HANDLE)(intptr_t)_get_osfhandle(_fileno(stderr));
    if (log_is_file) crash_log_name = "tenchu.log";
    HMODULE dh = LoadLibraryA("dbghelp.dll");
    crash_md = dh ? (minidump_fn)(void *)GetProcAddress(dh, "MiniDumpWriteDump") : NULL;
    SetUnhandledExceptionFilter(crash_filter);
}
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) {
    static volatile LONG once;
    static volatile DWORD first_tid;
    if (InterlockedExchange(&once, 1)) {   /* a second crash meanwhile */
        if (first_tid == GetCurrentThreadId()) TerminateProcess(GetCurrentProcess(), ep->ExceptionRecord->ExceptionCode);   /* the same thread (in the box's message loop): end at once */
        Sleep(INFINITE);                  /* another thread waits for the report */
    }
    first_tid = GetCurrentThreadId();
    char cwd[4 * MAX_PATH] = "";   /* UTF-8 paths: up to 3 bytes a letter */
    GetCurrentDirectoryA(sizeof cwd, cwd);
    HMODULE base = GetModuleHandleA(NULL);
    u64 at = (u64)(uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    crash_txt = CreateFileA("tenchu_crash.txt", GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    int txt_opened = crash_txt != INVALID_HANDLE_VALUE;
    if (!txt_opened) DeleteFileA("tenchu_crash.txt");   /* an older run's report is never listed with this one */
    {   /* the report's head: no folder names in it (the box shows the folder) */
        const char *app_version(void); SYSTEMTIME t; GetLocalTime(&t);
        char h[160]; DWORD w;
        int n = snprintf(h, sizeof h, "Tenchu: Fatal Shadows recomp %s, crash at %04u-%02u-%02u %02u:%02u:%02u\r\n", app_version(),
                         t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        if (crash_txt != INVALID_HANDLE_VALUE && n > 0 && !(WriteFile(crash_txt, h, (DWORD)n, &w, NULL) && w == (DWORD)n)) crash_txt_ok = 0;
    }
    crash_log("CRASH: exception %08lx at %p (exe+%llx) on thread %lu, frame %llu, EE ra %08x pc-ish %08x\n",
        ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress,
        (unsigned long long)(at - (u64)(uintptr_t)base), GetCurrentThreadId(), (unsigned long long)g_frame, GW(31), GW(31) - 8);
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        ULONG_PTR kind = ep->ExceptionRecord->ExceptionInformation[0];
        crash_log("CRASH: %s address %p\n", kind == 0 ? "reading" : kind == 1 ? "writing" : kind == 8 ? "executing" : "accessing",
                  (void *)ep->ExceptionRecord->ExceptionInformation[1]);
    }
    int dumped = 0;
    minidump_fn md = crash_md;
    DeleteFileA("tenchu_crash.dmp");   /* an older run's: never left beside this run's report */
    if (md) {
        HANDLE f = CreateFileA("tenchu_crash.dmp.part", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            /* MINIDUMP_EXCEPTION_INFORMATION is packed to 4 (dbghelp.h): the pointer sits at offset 4 */
#pragma pack(push, 4)
            struct { DWORD tid; EXCEPTION_POINTERS *ep; BOOL client; } mei = { GetCurrentThreadId(), ep, FALSE };
#pragma pack(pop)
            /* MiniDumpNormal: the threads' stacks and the loaded modules only (a few hundred KB) */
            dumped = md(GetCurrentProcess(), GetCurrentProcessId(), f, 0, &mei, NULL, NULL) != 0;
            CloseHandle(f);
            if (dumped) dumped = MoveFileExA("tenchu_crash.dmp.part", "tenchu_crash.dmp", MOVEFILE_REPLACE_EXISTING) != 0;
            if (!dumped) DeleteFileA("tenchu_crash.dmp.part");
        }
    }
    int ini = CopyFileA("tenchu.ini", "tenchu_crash.ini", FALSE) != 0;   /* the settings of this run (none on a fresh install) */
    if (!ini) DeleteFileA("tenchu_crash.ini");
    crash_log("CRASH: %s\n", dumped ? "minidump written to tenchu_crash.dmp" : "no minidump (dbghelp.dll missing or failed)");
    if (crash_txt != INVALID_HANDLE_VALUE) {
        HANDLE t = crash_txt; crash_txt = INVALID_HANDLE_VALUE; CloseHandle(t);
        if (!crash_txt_ok) DeleteFileA("tenchu_crash.txt");   /* a cut-off report (a full disk) is not left */
    }
    int txt = txt_opened && crash_txt_ok;
    if (show_window) {
        char msg[2000];
        snprintf(msg, sizeof msg, "Tenchu stopped because of an error (exception %08lx at exe+%llx, frame %llu).\n\n"
                 "These files are in %s:\n  %s\n%s%s%s\n"
                 "They stay on this PC: nothing is sent. They hold folder names and pieces of the game's memory. "
                 "If you want to report the crash, attach them to an issue on the project's GitHub page.\n\n"
                 "(Your memory card files are not affected.)",
                 ep->ExceptionRecord->ExceptionCode, (unsigned long long)(at - (u64)(uintptr_t)base), (unsigned long long)g_frame,
                 cwd, crash_log_name, txt ? "  tenchu_crash.txt\n" : "", dumped ? "  tenchu_crash.dmp\n" : "  (no crash dump could be written)\n",
                 ini ? "  tenchu_crash.ini (your settings)\n" : "");
        MessageBoxA(NULL, msg, "Tenchu: crash", MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TASKMODAL);
    }
    return EXCEPTION_EXECUTE_HANDLER;   /* end the process (exit code = the exception code) */
}
void crash_test_check(void) {   /* kernel.c, each vblank */
    static long long at = -2; if (at == -2) { const char *e = getenv("CRASH_TEST"); at = e ? atoll(e) : -1; }
    if (at >= 0 && (long long)g_frame == at) { LOG("CRASH_TEST: raising an access violation\n"); *(volatile int *)(uintptr_t)8 = 1; }
}

ee_fn ee_lookup(u32 addr) {
    unsigned lo = 0, hi = ee_table_count;
    while (lo < hi) {
        unsigned m = (lo + hi) / 2;
        if (ee_table[m].addr == addr) return ee_table[m].fn;
        if (ee_table[m].addr < addr) lo = m + 1; else hi = m;
    }
    return 0;
}

/* interp.c: with RECOMP_DISCOVER=1 a missing function is logged once and interpreted, so one run finds them all */
int interp_on(void);
int interp_plausible(u32 a);
void ee_interp(u32 pc);
static int discover(u32 addr) {
    static u32 seen[4096]; static unsigned nseen;
    addr &= 0x1fffffff;
    if (!interp_on() || !interp_plausible(addr)) return 0;
    unsigned k = 0;
    while (k < nseen && seen[k] != addr) k++;
    if (k == nseen) {
        if (nseen < sizeof seen / sizeof *seen) seen[nseen++] = addr;
        LOG("ee: interpreting missing function %08x (ra %08x)\n", addr, GW(31));
        FILE *m = fopen("missing_entries.txt", "a");
        if (m) { fprintf(m, "%08x\n", addr); fclose(m); }
    }
    ee_interp(addr);
    return 1;
}

void ee_call(u32 addr) {
    ee_fn f = ee_lookup(addr & 0x1fffffff);
    if (!f) {
        if (discover(addr)) return;
        LOG("ee: call to unknown address %08x (ra %08x)\n", addr, GW(31));
        missing_code(addr, "called");
    }
    f();
}

void call_guest(u32 addr) { ee_call(addr); }

void ee_bad(u32 pc, u32 w) { LOG("ee: bad instruction %08x at %08x\n", w, pc); exit(4); }
void ee_fallthrough(u32 pc) {
    if (discover(pc)) return;
    LOG("ee: fell off function into %08x\n", pc);
    missing_code(pc, "ran into");
}
void ee_break(u32 pc, u32 code) { LOG("ee: break %u at %08x\n", code, pc); }

static void load_elf(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { LOG("cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    u8 *d = malloc(n); if (fread(d, 1, n, f) != (size_t)n) exit(1); fclose(f);
    u32 phoff; u16 phnum; memcpy(&phoff, d + 0x1c, 4); memcpy(&phnum, d + 0x2c, 2);
    for (int k = 0; k < phnum; k++) {
        u32 ph[8]; memcpy(ph, d + phoff + 32 * k, 32);
        if (ph[0] != 1) continue;
        memcpy(ee_ram + (ph[2] & 0x1ffffff), d + ph[1], ph[4]);
        memset(ee_ram + (ph[2] & 0x1ffffff) + ph[4], 0, ph[5] - ph[4]);
    }
    free(d);
}

#ifdef EE_WATCH
u32 ee_watch_lo = 0xffffffffu, ee_watch_hi;
static int watch_init;
void ee_watch_hit(u32 a, int n, u64 v) {
    static int hits;
    if (hits++ > 400) return;
#ifdef EE_TRACE
    extern u32 ee_trace_buf[1 << 22]; extern u32 ee_trace_pos;
    LOG("watch: frame %llu write%d %08x = %llx  (fn", (unsigned long long)g_frame, n * 8, a, (unsigned long long)v);
    for (int k = 1; k <= 10; k++) LOG(" %08x", ee_trace_buf[(ee_trace_pos - k) & 0x3fffff]);   /* most recent first */
    LOG(") a0 %08x a1 %08x a2 %08x s4 %08x ra %08x\n", GW(4), GW(5), GW(6), GW(20), GW(31));
#else
    LOG("watch: frame %llu write%d %08x = %llx  ra %08x\n", (unsigned long long)g_frame, n * 8, a, (unsigned long long)v, GW(31));
#endif
}
static void watch_setup(void) {
    const char *e = getenv("EE_WATCH");
    if (watch_init++ || !e) return;
    char *c; u32 lo = (u32)strtoul(e, &c, 16), len = *c == ':' ? (u32)strtoul(c + 1, 0, 16) : 8;
    ee_watch_lo = lo & 0x1ffffff; ee_watch_hi = ee_watch_lo + len;
    LOG("watch: EE stores to %08x..%08x\n", ee_watch_lo, ee_watch_hi);
}
#else
static void watch_setup(void) {}
#endif

#ifdef EE_TRACE
u32 ee_trace_buf[1 << 22]; u32 ee_trace_pos;
u32 ee_count_addr[8], ee_count_hits[8]; int ee_count_n;
static void count_init(void) __attribute__((constructor));
static void count_init(void) {
    const char *e = getenv("EE_COUNT");
    while (e && *e && ee_count_n < 8) { char *x; ee_count_addr[ee_count_n++] = (u32)strtoul(e, &x, 16); e = *x == ',' ? x + 1 : x; if (x == e && *e) break; }
}
static void trace_dump(void) {
    for (int i = 0; i < ee_count_n; i++) LOG("count: fn %08x entered %u times\n", ee_count_addr[i], ee_count_hits[i]);
    if (getenv("EE_COUNT")) return;     /* counting only: skip the 4M-line trace file */
    FILE *f = fopen("trace.txt", "w");
    if (!f) return;
    u32 n = ee_trace_pos < (1u << 22) ? ee_trace_pos : (1u << 22);
    for (u32 k = ee_trace_pos - n; k != ee_trace_pos; k++) fprintf(f, "%08x\n", ee_trace_buf[k & 0x3fffff]);
    fclose(f);
    LOG("trace: %u entries written to trace.txt\n", n);
}
#else
static void trace_dump(void) {}
#endif

/* entry hooks: tools/recomp_ee.py emits ee_hook(addr) at the start of the
 * functions in its HOOKS set, so the runtime can look at or adjust arguments
 * (ee_hook below); an unknown hooked function logs its arguments (debug). */
volatile int g_ws_active = -1;
static int ws_last_wide = WS_16_9;   /* the wide ratio to come back to when the game's own option turns widescreen on */
/* what is on screen: WS_OFF while the game's option is off, else the chosen ratio */
static int ws_mode(void) {
    int mode = g_cfg.widescreen, on = g_ws_active < 0 ? mode != WS_OFF : g_ws_active;
    return !on ? WS_OFF : mode != WS_OFF ? mode : ws_last_wide;
}
/* the shape of the picture on screen: wide only while the game draws its 3D view (see ws_sync),
   so the title, menus and story pages, drawn for 4:3, keep their shape */
static volatile int g_ws_2d = 1;
int ws_active(void) { return g_ws_2d ? WS_OFF : ws_mode(); }
void ws_aspect(int mode, int *an, int *ad) {   /* 21:9 is 43:18, the shape of 3440 x 1440 */
    static const int n[WS_COUNT] = { 4, 16, 43, 32 }, d[WS_COUNT] = { 3, 9, 18, 9 };
    *an = n[mode]; *ad = d[mode];
}
/* the game's two camera setters take the aspect in f12: 4/3, or 16/9 with its widescreen option. 21:9 and
   32:9 go in the place of 16/9. The game keeps the value and hands it back (global 0x22df54), so the other
   wide ratios are replaced too: a change in the menu reaches the race view at once. */
static void ws_camera(void) {
    float a = ee.fpr[12].f;
    if (a != 16.0f / 9.0f && a != 43.0f / 18.0f && a != 32.0f / 9.0f) return;
    int mode = g_cfg.widescreen;
    if (mode == WS_OFF) {   /* the game's own option was just turned on and ws_sync has not seen it yet: the
                               chosen ratio (Codex). Else a 16:9 the game still holds after Off: as before */
        u32 p = mr32(0x0022dd84u);
        int on = p >= 0x00100000u && p <= 0x01ffff00u && !(p & 3) && mr32(p) == 0x01000098u && (mr32(p + 0x28) & 1);
        mode = on ? ws_last_wide : WS_16_9;
    }
    int an, ad; ws_aspect(mode, &an, &ad);
    ee.fpr[12].f = (float)an / (float)ad;
}

/* Widescreen (Tenchu has no option of its own: tenchu.ini / the F1 menu choose it). The game keeps
 * the projection's x and y aspect at 0x4fd8d4 / 0x4fd8d8 (set once by fn 12eef0: 1.0 and 0.625) and
 * its four view builders (fn 12f5c0, 1f7160, 1f8970, 1fe010) read them every frame. A smaller x aspect
 * draws the picture narrower, so a wide presentation shows the right shapes with more on the sides.
 * The main view's clip box (512.0f wide at 0x12f738, a lui the recompiler hands to ws_clip_width)
 * grows by the same factor, or the sides would stay empty. Where to look came from the PCSX2
 * community widescreen patch for this disc (it writes 0.75 and 684.0). Called each vblank (kernel.c). */
static float ws_xaspect(void) {   /* the shape on screen: the title's 3D curtains are drawn behind a 4:3 picture */
    int mode = ws_active(); if (mode == WS_OFF) return 1.0f;
    int an, ad; ws_aspect(mode, &an, &ad);
    return (4.0f * ad) / (3.0f * an);
}
u32 ws_clip_width(void) {
    float w = 512.0f / ws_xaspect(); u32 u; memcpy(&u, &w, 4); return u;
}
void ws_sync(void) {
    static u32 last;                                  /* the value we wrote last */
    g_ws_active = -1;                                 /* no game option: ws_mode() follows g_cfg */
    /* 2D (4:3) once VU1 has not run for 20 frames, wide at once when it runs. VU1 runs only for the
       3D world (from the level's first frame); the 3D view setup itself also runs behind the title
       and menus, so it is no sign (checked along the route, 2026-12-13) */
    extern volatile unsigned g_vu1_starts; static unsigned seen; static u64 vu1_frame;
    if (g_vu1_starts != seen) { seen = g_vu1_starts; if (g_frame > 60) vu1_frame = g_frame + 1; }   /* one run at boot (frame 4) */
    /* a level runs hidden behind the tutorial's menu (state 1) and its pages (2); 4 is a lesson. Leaving (8) stays
       set afterwards, so there the menu must still be open (pad.c TUTOR_MENU) */
    u32 tutor = mr16(0x0068a068u);
    int is2d = !vu1_frame || g_frame + 1 - vu1_frame > 20 || (tutor & 3) || ((tutor & 8) && mr32(0x00477e0cu));
    if (is2d != g_ws_2d) {
        g_ws_2d = is2d;
        if (ws_mode() != WS_OFF) LOG("ws: picture %s at frame %llu\n", is2d ? "4:3 (no 3D view)" : "wide (3D view)", (unsigned long long)g_frame);
    }
    float want = ws_xaspect(); u32 w; memcpy(&w, &want, 4);
    u32 cur = mr32(0x004fd8d4u);
    if (cur == w) return;
    if (cur != 0x3f800000u && cur != last) return;    /* not set yet (0), or a value the game chose itself */
    mw32(0x004fd8d4u, w); last = w;
}

/* debug: tools/recomp_ee.py --bbtrace ADDR logs every basic block of a function */
void ee_bb(u32 a) {
    static long long from = -1, to; if (from < 0) { from = getenv("BB_FROM") ? atoll(getenv("BB_FROM")) : 0; to = getenv("BB_TO") ? atoll(getenv("BB_TO")) : (1ll << 62); }
    if ((long long)g_frame < from || (long long)g_frame > to) return;   /* BB_FROM / BB_TO=<frame>: trace only that range */
    LOG("bb %08x v0 %08x v1 %08x a0 %08x a1 %08x s0 %08x s1 %08x sp %08x\n", a, GW(2), GW(3), GW(4), GW(5), GW(16), GW(17), GW(29));
}

int gs_rowcache_get(u32 bitblt, u32 x0, u32 y, u32 out[32]);
u32 g_cam_runs;   /* runs of the game's camera update (fn 0x001f02f0): pad.c cam_look writes once per run */
int ee_hook(u32 a) {
    if (a == 0x001f02f0u) { g_cam_runs++; return 0; }
    if (a == 0x00105c98u) return mpeg_picture();   /* libmpeg: one picture (ipu.c) */
    if (a == 0x0010b928u) return mpeg_csc();       /* libmpeg: its colours */
    if (a == 0x0017ded0u) { extern void pad_sneak_turn(void); pad_sneak_turn(); return 0; }   /* the character turns */
    if (a == 0x001e7550u || a == 0x001dbbe0u) { extern void pad_god_mode(int); if (g_cfg.god_mode) pad_god_mode(a == 0x001e7550u); return 0; }
    if (a == 0x001609b0u || a == 0x001608a0u) { ws_camera(); return 0; }
    if (a == 0x0015abf0u) {   /* the game's fatal error: printf-style message, then an endless error screen */
        char msg[160]; u32 p = GW(4); int k = 0;
        while (k < 159 && mr8(p + k)) { msg[k] = (char)mr8(p + k); k++; }
        msg[k] = 0;
        LOG("game fatal error at frame %llu: \"%s\" a1 %08x a2 %08x ra %08x\n", (unsigned long long)g_frame, msg, GW(5), GW(6), GW(31));
        return 0;
    }
    if (a == 0x001618e0u) {   /* lens-flare pixel query (x a1, y a2): see gs.c "row cache" */
        static int on = -1; if (on < 0) { const char *e = getenv("FLARE_ASYNC"); on = !(e && *e == '0'); }
        extern int g_gs_mt;
        if (!on || !g_gs_mt) return 0;
        if (!mr8(GW(28) - 31236)) return 0;                 /* the packet header is not built yet: the game's path */
        u32 bitblt = mr32(0x700001e0u), psm = (bitblt >> 24) & 63;
        if (psm != 0x00 && psm != 0x30) return 0;            /* 32-bit colour or Z only (8 qw = 32 pixels) */
        u32 x = GW(5), x0 = x & 0x7e0, y = GW(6) & 0x7ff;
        u32 row[32];
        int have = gs_rowcache_get(bitblt, x0, y, row);
        /* the next answer: a read on the GS stage. Each one waits for the GPU there (a
           synchronous download, ~8 ms), so at most one every FLARE_EVERY frames (default
           4) once a row is cached: the glare then follows the sun up to 4 frames late */
        /* 4 also with Vulkan's non-waiting Z reads: each read flushes the batch and
           breaks the indirect runs; every frame gave 82 gaps, every 4 frames 7 (Monaco,
           sun in view, real time, 2026-12-04) */
        static int every = -1; if (every < 0) { const char *e = getenv("FLARE_EVERY"); every = e ? atoi(e) : 4; if (every < 1) every = 1; }
        /* the budget (one refresh per `every` frames) goes to the row queried within the
           last `every` frames that was refreshed longest ago, so with several rows per
           frame the first one does not take every refresh (Codex) */
        static u64 last_req;
        static struct { u32 bitblt, x0, y; u64 queried, refreshed; } fr[16]; static int fr_next;
        int me = -1;
        for (int i = 0; i < 16; i++) if (fr[i].queried && fr[i].bitblt == bitblt && fr[i].x0 == x0 && fr[i].y == y) me = i;
        if (me < 0) { me = fr_next; fr_next = (fr_next + 1) & 15; fr[me].bitblt = bitblt; fr[me].x0 = x0; fr[me].y = y; fr[me].refreshed = 0; }
        fr[me].queried = g_frame + 1;                         /* +1: 0 = empty slot */
        int go = have != 2;
        if (!go && g_frame - last_req >= (u64)every) {
            int oldest = me;
            for (int i = 0; i < 16; i++)
                if (fr[i].queried && g_frame + 1 - fr[i].queried <= (u64)every && fr[i].refreshed < fr[oldest].refreshed) oldest = i;
            go = oldest == me;
        }
        if (go) { void gst_rowread(u32, u32, u32); gst_rowread(bitblt, x0, y); last_req = g_frame; fr[me].refreshed = g_frame + 1; }
        if (!have) return 0;                                 /* the first query of a row: the exact, waiting path */
        for (int k = 0; k < 32; k++) mw32(0x70000230u + 4 * k, row[k]);
        GD(2) = (u64)(s64)(s32)row[x & 31];
        { static u64 n; if (++n == 1) LOG("flare: answering the pixel query from the row cache (buffer psm %02x; FLARE_ASYNC=0: wait as the game does)\n", psm); }
        return 1;
    }
    LOG("hook %08x: a0 %08x a1 %08x a2 %08x a3 %08x ra %08x\n", a, GW(4), GW(5), GW(6), GW(7), GW(31));
    return 0;
}

static void on_exit_report(void) { trace_dump(); fflush(stdout); fflush(stderr); }

void check_frame_limit(void) {
    {   /* LOG_VIF_AT=<frame>: VIF + DMA tag logging from that frame on (debug, getenv cached) */
        static long long at = -2; if (at == -2) { const char *e = getenv("LOG_VIF_AT"); at = e ? atoll(e) : -1; }
        if (at >= 0 && (long long)g_frame == at) { extern int g_log_vif; g_log_vif = 2; LOG("vif: logging from frame %llu\n", (unsigned long long)g_frame); at = -1; }
    }
    {   /* LOG_GS_AT=<frame>[:level]: GS batch logging from that frame on (use with GS_THREAD=0) */
        static long long at = -2; static int lvl = 2;
        if (at == -2) { const char *e = getenv("LOG_GS_AT"); at = e ? atoll(e) : -1; if (e && strchr(e, ':')) lvl = atoi(strchr(e, ':') + 1); }
        if (at >= 0 && (long long)g_frame == at) { extern int g_log_gs; g_log_gs = lvl; LOG("gs: logging (level %d) from frame %llu\n", lvl, (unsigned long long)g_frame); at = -1; }
    }
    {   /* EE_DUMP_AT=<frame>,<frame>,... in ascending order (debug, parsed once): EE RAM to ee_<frame>.bin in the
           working folder (the game folder: the game changes into it) */
        static u64 at[64]; static int n = -1, k;
        if (n < 0) { n = 0; const char *e = getenv("EE_DUMP_AT"); while (e && *e && n < 64) { char *x; at[n++] = strtoull(e, &x, 10); e = *x == ',' ? x + 1 : x; if (x == e) break; } }
        while (k < n && at[k] < g_frame) k++;
        if (k < n && at[k] == g_frame) { char nm[40]; snprintf(nm, sizeof nm, "ee_%llu.bin", (unsigned long long)g_frame);
            FILE *f = fopen(nm, "wb"); if (f) { fwrite(ee_ram, 1, sizeof ee_ram, f); fclose(f); } k++; }
    }
    if (max_frames && g_frame >= max_frames) {
        extern void kernel_dump(void);
        LOG("frame limit reached\n"); kernel_dump(); ipu_stats();
        if (getenv("EE_DUMP")) { FILE *f = fopen(getenv("EE_DUMP"), "wb"); if (f) { fwrite(ee_ram, 1, 32 << 20, f); fclose(f); } }
        gst_sync(); gst_stats();
        { void gsgl_stats(void), vif_stats(void), vu_stats(void), gs_clut_stats(void); gsgl_stats(); gs_clut_stats(); vif_stats(); vu_stats(); spu2_stats(); }
        { extern u64 n_poll_skips, n_poll_skipped_cycles;
          LOG("hw: %llu poll loops skipped ahead, %.1f s of emulated time\n", (unsigned long long)n_poll_skips, n_poll_skipped_cycles / 294912000.0);
          { extern u64 n_csr_syncs, n_csr_early, n_rb_syncs, n_rb_qw; extern u32 g_csr_spin_ra;
            { u32 *hw_dma_regs(int ch); extern u32 dmac_ctrl, dmac_stat, vif1_dbg_stat(void);
              for (int ch = 0; ch < 3; ch++) { u32 *r = hw_dma_regs(ch);
                  LOG("dma: ch%d chcr %08x madr %08x qwc %04x tadr %08x\n", ch, r[0], r[1], r[2], r[3]); }
              LOG("dma: D_CTRL %08x D_STAT %08x, VIF1_STAT %08x\n", dmac_ctrl, dmac_stat, vif1_dbg_stat());
              extern u64 n_p3_pulses, n_p3_waits, n_p3_timeouts, n_p3_flushes;
              LOG("path3: %llu packets let through by MSKPATH3 0, %llu VIF1 waits for PATH3, %llu ended by a vblank, %llu held chains sent with VIF1 idle\n",
                  (unsigned long long)n_p3_pulses, (unsigned long long)n_p3_waits, (unsigned long long)n_p3_timeouts, (unsigned long long)n_p3_flushes); }
            LOG("hw: GS drains: %llu in CSR spins (last ra %08x), %llu FINISH answered early, %llu read-backs (%llu qw)\n",
                (unsigned long long)n_csr_syncs, g_csr_spin_ra, (unsigned long long)n_csr_early, (unsigned long long)n_rb_syncs, (unsigned long long)n_rb_qw); } }
        exit(0);
    }
}

/* The last run's wrc.log becomes wrc_prev.log, older ones move down to wrc_9.log. It moves aside first
   (wrc_rot.log): if another copy holds it open, that fails and the older logs stay where they are. A move that
   fails (a viewer holds a file) stops the shift, so no newer log goes over an older one; wrc_rot.log waits
   for the next run. */
static int log_move(const char *from, const char *to) {
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) || GetLastError() == ERROR_FILE_NOT_FOUND;
}
static void shift_logs(void) {   /* wrc_rot.log, if there is one, into the row */
    if (GetFileAttributesA("tenchu_rot.log") == INVALID_FILE_ATTRIBUTES) return;
    for (int n = 8; n >= 2; n--) {
        char from[16], to[16]; snprintf(from, sizeof from, "tenchu_%d.log", n); snprintf(to, sizeof to, "tenchu_%d.log", n + 1);
        if (!log_move(from, to)) return;
    }
    if (log_move("tenchu_prev.log", "tenchu_2.log")) log_move("tenchu_rot.log", "tenchu_prev.log");
}
static void rotate_logs(void) {
    shift_logs();   /* one left by a run that stopped here */
    if (MoveFileExA("tenchu.log", "tenchu_rot.log", 0)) shift_logs();   /* never over a waiting one */
    else if (GetFileAttributesA("tenchu_rot.log") != INVALID_FILE_ATTRIBUTES) log_move("tenchu.log", "tenchu_prev.log");
}

int main(int argc, char **argv) {
    log_privacy_init();   /* before anything is logged or another thread starts */
    const char *disc = ".";
    int gs_scale = 2, scale_given = 0;
    int log_level_cli = -1;   /* --log-level normal|verbose */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--log-sys") && i + 1 < argc) g_log_sys = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--log-io")) g_log_io = 1;
        else if (!strcmp(argv[i], "--log-ipu")) { extern int g_log_ipu; g_log_ipu = 1; }
        else if (!strcmp(argv[i], "--no-movies")) { extern int g_no_movies; g_no_movies = 1; }
        else if (!strcmp(argv[i], "--log-iop")) { extern int g_log_iop; g_log_iop = 1; }
        else if (!strcmp(argv[i], "--turbo")) { g_turbo = 1; extern int g_turbo_cli; g_turbo_cli = 1; }
        else if (!strcmp(argv[i], "--no-audio")) g_no_audio = 1;
        else if (!strcmp(argv[i], "--log-mc")) { extern int g_log_mc; g_log_mc = 1; }
        else if (!strcmp(argv[i], "--log-frames")) { extern int g_log_frames; g_log_frames = 2; }   /* 2: presents too */
        else if (!strcmp(argv[i], "--log-level")) {   /* normal | verbose: wins over tenchu.ini log_level */
            if (i + 1 < argc && (!_stricmp(argv[i + 1], "normal") || !_stricmp(argv[i + 1], "verbose"))) log_level_cli = !_stricmp(argv[++i], "verbose");
            else { LOG("--log-level needs normal or verbose\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--log-spu") && i + 1 < argc) g_log_spu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--log-pad")) { extern int g_log_pad; g_log_pad = 1; }
        else if (!strcmp(argv[i], "--no-window")) show_window = 0;
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) { i++; gs_scale = strcmp(argv[i], "auto") ? atoi(argv[i]) : SCALE_MATCH; scale_given = 1; }
        else if (!strcmp(argv[i], "--image") && i + 1 < argc) {
            /* made absolute now: the disc folder below becomes the current directory */
            /* UTF-8 (utf8.manifest) takes up to 3 bytes a letter: room for that; a name still too long fails here,
               not later with a cut path (Codex) */
            static char full[4 * MAX_PATH]; extern const char *g_disc_image;
            DWORD n = GetFullPathNameA(argv[++i], sizeof full, full, NULL);
            if (n == 0 || n >= sizeof full) { LOG("disc image path too long: %s\n", argv[i]); return 1; }
            g_disc_image = full;
        }
        else if (!strcmp(argv[i], "--log-vif") && i + 1 < argc) { extern int g_log_vif; g_log_vif = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--log-gs") && i + 1 < argc) { extern int g_log_gs; g_log_gs = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) max_frames = strtoull(argv[++i], 0, 10);
        else disc = argv[i];
    }
    setvbuf(stderr, NULL, _IONBF, 0);
    atexit(on_exit_report);
    { void prof_init(void); prof_init(); }
    watch_setup();
    if (!SetCurrentDirectoryA(disc)) { LOG("cannot enter disc folder %s\n", disc); return 1; }
    /* above normal: background work (builds, other programs) must not take the
       EE and graphics threads' time; frames late by that were audio underruns */
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    /* A normal launch (stderr is the console, e.g. the Play WRC shortcut with its
       window minimized) keeps the log in the disc folder: wrc.log for this run,
       wrc_prev.log for the one before, then wrc_2.log to wrc_9.log (10 runs).
       Test runs redirect stderr and are left alone. */
    int log_is_file = 0;
    if (GetFileType(GetStdHandle(STD_ERROR_HANDLE)) == FILE_TYPE_CHAR) {
        rotate_logs();
        if (freopen("tenchu.log", "w", stderr)) { setvbuf(stderr, NULL, _IONBF, 0); log_is_file = 1; }
    }
    crash_install(log_is_file);   /* after the log moved to wrc.log */
    { void gsgl_watch_program(void); gsgl_watch_program(); }   /* WRC_WATCH_PID: close when the launcher's program ends */
    if (!mc_claim()) {
        LOG("another copy of the game is running from this folder\n");
        if (show_window) MessageBoxA(NULL, "The game is already running from this folder. Close that one first.", "Tenchu: Fatal Shadows", MB_OK | MB_ICONINFORMATION);
        return 8;
    }
    { const char *app_version(void); LOG("version: %s\n", app_version()); }
    config_load("tenchu.ini");
    {   /* log level (from Mat Hoffman 2 and BMX 2): verbose adds the memory-card calls, pad changes and the
         * frame-timing lines over their thresholds (slow frames, pace and present gaps) a bug report needs;
         * --log-frames (2) also logs presents over 3 ms. Normal leaves the --log-* switches as given. */
        int verbose = log_level_cli >= 0 ? log_level_cli : g_cfg.log_verbose;
        if (verbose) {
            extern int g_log_mc, g_log_pad, g_log_frames;
            g_log_mc = g_log_pad = 1;
            if (g_log_frames < 1) g_log_frames = 1;
        }
        LOG("log: level %s\n", verbose ? "verbose" : "normal");
    }
    /* a scripted run (PAD_SCRIPT) ignores connected controllers: a resting or
       bumped pad would add input the script did not ask for */
    if (getenv("PAD_SCRIPT") && g_cfg.gamepad) { g_cfg.gamepad = 0; LOG("pad: PAD_SCRIPT set, controllers ignored\n"); }
    if (g_cfg.scale && !scale_given) gs_scale = g_cfg.scale;
    if (!g_cfg.frame_limit) g_turbo = 1;
    hw_init();
    { void ipu_init(void); ipu_init(); }
    { void gs_init(int, int); gs_init(show_window, gs_scale); }
    gst_init();
    spu2_init();
    load_elf(elf_name);
    sif_init();
    kernel_init();
    ee.fcr31 = 0x01000001;
    GD(29) = 0x01f00000;
    ee.intr_enabled = 1;   /* the kernel starts the ELF with EIE set; Tenchu's StartThread wrapper checks it */
    LOG("boot: entry %08x, %u functions\n", ee_entry, ee_table_count);
    ee_call(ee_entry);
    LOG("boot: entry returned\n");
    return 0;
}
