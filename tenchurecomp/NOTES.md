# Tenchu: Fatal Shadows (USA, SLUS-21129) static recomp

Started 2026-12-12. Everything lives in `D:\Recomp\Tenchu - Fatal Shadows (USA)\`:
the disc image `SLUS-21129 (1.00).iso`, `disc\` (files taken from it),
`tenchurecomp\` (this code), `shots\` (screenshots). Not a git repo yet.

Runtime and tools were copied from the WRC recomp
(`Downloads\Compressed\WRC - World Rally Championship (USA)\wrcrecomp`, release
v0.1.8) and changed only where Tenchu needed it. Many WRC-only parts are still
in the runtime (wrc.ini name, autopilot, WRC widescreen hook, window title):
they are inert for Tenchu but should be renamed or removed later.

## Build and run

    sh regen.sh                     # EE C code from ../disc/SLUS_211.29 into gen/ (3 s)
    PATH="/c/RecompDev/Toolchain/bin:$PATH" EXE=build/tenchu.exe sh build.sh
    build/tenchu.exe --turbo --no-window --frames 1500 ../disc
    GS_SHOT="D:/Recomp/Tenchu - Fatal Shadows (USA)/shots/s1" GS_SHOT_EVERY=100 ...   # absolute, forward slashes
    python -I tools/sheet.py ../shots/s1.png 4 ../shots/s1/*.ppm

`build.sh` defaults to `build/wrc.exe`: always pass `EXE=build/tenchu.exe`.

## Disc

- Boot ELF `SLUS_211.29` (3.6 MB, stripped, MIPS). 4668 functions, 193 jump tables.
- No .IRX files on the disc. The IOP modules are linked into the ELF and loaded
  with LoadModuleBuffer (loadfile fn 6). `tools/irxextract.py` cuts them out
  to `disc\irx\`:

  | module | size | how it runs |
  |---|---|---|
  | K2SoundDriver v1.14 | 57935 | recompiled: `gen_iop/iop_k2snd.c` at 0x80000, sids 0x12345/0x12346 |
  | sio2man, padman, mcman, mcserv | | HLE (pad.c, mc.c) |
  | Sound_Device_Library (libsd), sdr_driver | | HLE (iop.c libsd, sif.c sdrdrv) |
  | cdvd_st_driver | 33521 | HLE (not checked yet) |
  | ck01 | 857 | not run (tiny; purpose unknown) |

- Movies: `BIN\*.BIN` are MPEG-2 program streams (pack header 000001BA):
  OPE.BIN (opening), NE/NA cut scenes (AE English, AJ Japanese audio), ST, SR, SOA.
- Data: ARC\ (menus, characters), STAGE\ (levels STGnn.SMP/SSP), SOUND\ (.KVB/.SE1/.SJ1), CSLBIN\.

## Fixes made for Tenchu (in order of the boot)

1. **Kernel syscall table search** (kernel.c 0x74/0x83). libkernel init
   (fn 119d08) sets syscalls 0x83 and 0x5a to its own functions, then calls
   FindAddress over 0x80000000-0x80080000 for both handler addresses until
   the two results agree on one table base. FindAddress returned 0: endless
   loop. Now SetSyscall records into a virtual table (SYS_TAB 0x80012000) and
   FindAddress searches it. The handlers are still never run.
2. **loadfile version** (sif.c fn 255): Tenchu's library (fn 1183a0) wants
   "3000" (WRC wanted "2340").
3. **LoadModuleBuffer** (sif.c fn 6): the module is in IOP memory at buf[0];
   `irx_buffer_name` reads its .iopmod name ("K2SOUNDDRIVER.IRX") and
   iop_load_module matches it against the recompiled modules.
4. **COP0 Status** (kernel.c cop0_read 12) now reports IE, user mode, EIE
   from EI/DI and EXL inside handlers; it read 0 before. And **EE interrupts
   start enabled** (main.c), as the real kernel starts the ELF. Tenchu's
   StartThread wrapper (fn 110be0) does DI via fn 119b60 and gives up when
   EIE reads 0, so the libkernel worker thread (entry 1107a0, deferred
   wake-ups) never started and the main thread slept forever.
5. **INTC_STAT polling** (hw.c intc_seen): the game waits for vblank in
   fn 10ff30 by clearing VBON and polling INTC_STAT while its own VBON
   handler is installed. The kernel clears the bit when it runs handlers, so
   the poll never saw it. Game reads now see every bit raised since the game
   last cleared it.
6. IOP thbase 8 **ExitThread** added (K2SoundDriver loader threads, IRX 85c80).
   Not yet run when these notes were written.

## State 2026-12-12

1500 frames headless: memory card check text, SEGA, FROM SOFTWARE, K2 logos
draw right. IPU decodes a movie after the logos (frames ~1400+ black so far).
One VU1 program runs interpreted (db6ea4c024c1c8e4). No sound check yet.

Still logged once per run: syscall 0x63 (a0=0xf, pc 10fd14, returns 0),
MMI 70000c28 (fn 28 sa 10) unimplemented.

## Next

- See what follows the logos (movie, title screen); find the route to the menu.
- Rename WRC leftovers: wrc.ini -> tenchu.ini, window title, log names.
- Check syscall 0x63 and MMI 70000c28.
- Sound: K2SoundDriver key-ons, SPU_WAV check.
