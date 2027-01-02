# Tenchu: Fatal Shadows (USA, SLUS-21129) static recomp

Started 2026-12-12. Everything lives in `D:\Recomp\Tenchu - Fatal Shadows (USA)\`:
the disc image `SLUS-21129 (1.00).iso`, `disc\` (files taken from it),
`tenchurecomp\` (this code), `shots\` (screenshots). Git repo at the game folder
(public: ADHD-TISM/Tenchu-Fatal-Shadows-Recomp; the user pushes).

Runtime and tools were copied from the WRC recomp
(`Downloads\Compressed\WRC - World Rally Championship (USA)\wrcrecomp`, release
v0.1.8) and changed only where Tenchu needed it. Many WRC-only parts are still
in the runtime (WRC's ee_hook bodies in main.c): inert for Tenchu; the autopilot is Tenchu's now ("Autopilot"). The names
(tenchu.ini, window title) and widescreen are Tenchu's now.

**New worktree or test copy (2027-01-01, learned on BMX 2):** git does not track the generated files: `gen/`, `gen_iop/`, and in `gen_vu/` the `vu*_rec.h` and `vu*_rec_*.c` files (only the `.pcs` lists are tracked). Copy them all from a working tree. Without `gen_vu/vu1_rec.h`, `vu.c` builds the VU interpreter only and gives no error (`__has_include` fallback). The game runs, but busy scenes are sluggish and the log says `VU1 code ... not recompiled, interpreting`. Do not copy `build/obj` from another tree, or `touch` the changed sources afterwards (build.sh rebuilds only sources newer than their object). `git diff` misses staged changes and new files: use `git diff HEAD` and check `git status`.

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

## Graphics in the level (2026-12-13)

Fixed:
- **PATH3 masking** (hw.c "PATH3 masking", vif.c MSKPATH3). Each object's texture and
  CLUT are streamed through PATH3 (GIF DMA ch2) into 0x3300 / 0x3480; the VIF1 list does
  per object: DIRECT (TEX0), MSKPATH3 0, MSKPATH3 1 (one PATH3 packet through), VU1 draw.
  fn 134b10 kicks ch1 then ch2 at once; the ch1 DMAC handler (fn 1356b0) kicks the
  post-effect PATH3 chain (fn 134c40) when the list ends. MSKPATH3 was ignored: all
  textures came after all draws (speckled ground). Rules now: ch2 stops between GIF
  packets while masked; MSKPATH3 0 lets one waiting packet through; VIF1 waits at a pulse
  only while this list's ch2 has not been kicked yet; a held chain goes when VIF1 ends
  or the game spins on D2_CHCR; a vblank only lets a waiting VIF1 go. Exit line
  "path3: ..." counts it; `--log-vif 1` logs kicks, pulses and GIF tags ("p3:").
  Wrong turns on the way, all visible as split/white frames: sending held PATH3 at a
  vblank, making VIF1 wait at pulses after the chain was used up, holding every chain
  kicked while VIF1 is idle (boot screens went black).
- **Poll skip** for idle CHCR of channels 8/9 (SPR): the level lost 13 s.
- **VU1**: 8 programs recompiled (the 8th, a416a43465acffeb, starts in the courtyard fight of mission 1;
  recorded 2026-12-15) (gen_vu/*.pcs; record with VU_RECORD over the route,
  then `python -I tools/recomp_vu.py gen_vu/vu1_rec.h gen_vu/vu1_*.bin`). VU_CHECK clean.
  Level ~90 fps turbo; GS stage is the busy one (~10 MB GIF data a frame).

- **Depth fog** (gs_gl.c depth_to_colour, 2026-12-13). The fog pass is the Z32 buffer (0xe00)
  read as PSMZ16 and drawn into a PSMCT16 view of the frame, FBMSK 0x3fff (top byte of each
  16-bit pixel written), in 8-pixel strips with the texture shifted by -8: CT16 pixels 8 apart
  are the two halves of one word, so the frame's high half gets the low half of the same
  pixel's depth: frame alpha = Z bits 8-14 (TEXA 0/0 makes bit 15 0). Z and colour layouts
  differ only by block XOR 24 at 16 and 32 bits, so this holds per pixel. Done through the
  device layer: depth read back, bits built, masked resolve into the CT32 target.
  Then `abe 2201` (ZTST GREATER, alpha 0x48 beyond one depth) and `abe 1010`
  ((Cd - Cs) * Ad + Cs, fog colour 04080b, ZTST GREATER) fog a band of distance. GL reads Ad
  from a copy of the target (u_dstc on unit 7, dev_batch.dst); Vulkan the same through the draw
  record's t1.w (tools/vk_shaders_from_gl.py, then `python -I tools/shaders.py build <glslang>`;
  glslang: Android SDK emulator/lib64/vulkan/glslangValidator.exe). GL and Vulkan frames identical.
  `GS_Z2A=0` off, `Z2A_DUMP=<frame>` writes the alpha as z2a_<frame>.pgm (it shows depth
  with bands where bits 8-14 wrap; the Z tests keep the fog inside one band). The effect at
  the start of mission 1 (close room) is small (mean change 3.5/255); not yet seen in an
  open view. All other route screens are byte-identical with and without it. In an open view
  (route_walk2, frame 9450) it matters a lot: without the pass the fog blend reads leftover
  alpha and drowns the distance in dark blue; with it the far lanterns and fence show.
- **PATH3 with the graphics thread on** (vif.c vif1_scan_flush, gst_vif1_upto): the EE's VIF1 scan
  queues its block for the worker only when it returns, so a packet released mid-block overtook the
  previous object's draw (speckles only with threads on). The scan now queues up to the MSKPATH3
  word first; the worker stops right after that word (stop_word) and keeps the rest of the qword.
  The flush position is bounded to the block (a stale one sent memory past the block and slipped
  the worker's stream: "vif1 (worker): unknown ..."). Threaded frames are byte-identical to
  GS_THREAD=0. Test it with `GS_THREAD=0` vs default when PATH3 work changes.
- PAD_SCRIPT takes stick directions: lup ldown lleft lright (rup ... for the right stick); Rin
  runs with the stick (route_walk2: ...,8500:ldown,8800:lleft,9000:lup,9400:lright,9600:-).
- **Speed in real time** (silent runs: SPU_VOLUME=0, --no-window, --log-frames). The level holds
  60 fps (EE ~2.5 ms a frame). The story pages / menus (frames ~3500-6000) were EE-bound at ~22 ms a
  frame: the movie player runs three priority-1 threads that yield to each other with
  RotateThreadReadyQueue (idle thread 1649a0 `for (;;) yield`, decoder 167c00, main fn 164160),
  130 M yields. kernel.c 0x2b now jumps to the next event after 8 yields in a row that each did
  under 400 cycles of work since the same thread's last yield (a decoder doing IPU work breaks
  the row). Whole route: 4 slow frames, 1 audio underrun (was 3375 / 197); screens unchanged.
  The exit dump lists the busiest syscalls and yields per thread.
- **Sound** in the level is real audio (SPU_WAV, diff/RMS 0.2; 112 key-ons on the route);
  not heard by ear yet. Clips: shots/level_audio.mp3, shots/movie_audio.mp3.
- Controls: the D-pad turns Rin in the level (scripted); Up did not move her (wall?).
- Main menu Level Select is locked on a fresh save (cursor reaches it, X does nothing):
  other levels need missions cleared by hand (or a save from a later point).
- Hand test: `Play Tenchu.lnk` in the game folder (tenchurecomp\build\tenchu.exe ..\disc,
  run from tenchurecomp; settings in tenchurecomp\tenchu.ini, log tenchu.log). disc\memcard
  already holds a save made by the early test runs.

Open:
- (history) **Depth fog was missing.** Per frame: `fb 0/8/2 msk 3fff tex e00/8/32` (the Z buffer read
  as PSMZ16, drawn into the CT32 frame through a CT16 view with FBMSK 0x3fff: depth bits
  land in the alpha/green top bits), then `abe 2201`, then `abe 1010`
  ((Cd - Cs) * Ad + Cs: fog colour by destination alpha). The renderer neither
  reinterprets CT16 writes into a CT32 target nor reads destination alpha (Ad is taken
  as 0x80), so skipping these passes (GS_SKIP) changes nothing in the picture. Needs:
  format-aliased writes into the target + Ad blending (see WRC docs/gs-date-design.md for
  the "copy the target, sample it" design).
- Glow pass at 0x1800 (CT32 256x256 also drawn as CT16S 512 wide): check after the fog.
- `GS_SKIP="fbp/fpsm/tbp/tpsm/abcd;..."` (hex, `*` any) drops batches: quickest way to see
  which pass makes a fault. Run variants in parallel with their own MC_ROOT copies of
  disc\memcard (the route depends on the save).

## State 2026-12-13: mission 1 loads

Headless, the scripted route below reaches mission 1 "Daughter of the Hagakure"
(Hagakure Village) with Rin standing in the level (frame ~8300). On the way: title,
main menu, Initial Settings, a new save file on the memory card ("Save complete"),
story intro, Item Select. Use `DMRECOMP_GFX_TEST=nopad` and `GS_SHOT_FROM=<frame>`.

    PAD_SCRIPT="1700:start,1706:-,2600:start,2606:-,3000:x,3006:-,3200:start,3206:-,3400:x,3406:-,3600:x,3606:-,3800:x,3806:-,4000:x,4006:-,4200:x,4206:-,4400:x,4406:-,4600:x,4606:-,4800:x,4806:-,5000:x,5006:-,5200:x,5206:-,5400:x,5406:-,5600:x,5606:-,5800:x,5806:-,6000:start,6006:-,8000:start,8006:-"

Two runs of the same route went different ways once (one into the tutorial pages,
one into the story), so runs are not fully repeatable yet; check by screenshot.

Open in the level:
- Washed-out grey frames come and go; colours purple and noisy (textures/CLUT or blending).
- 7 VU1 programs run interpreted (db6ea4c0..., b09a1d01..., 6692a250..., 324469c8...,
  374d5f70..., 43d9e07a..., 4b521ee2...): record and recompile them (VU_RECORD, recomp_vu.py).

Fixes that got past the Loading screen and the 20 fps:
- **IOP heap above K2's bss** (iop.c HEAP_BASE 0x152000). K2SoundDriver's memsz is
  0xd10f0 with a 512 KB music stream buffer at 0x90d00. The heap at 0xa0000 put
  the stream thread's stack inside it, the refill overwrote the reader's saved size,
  the stream never reported "playing" (DMA {2, 0} to EE 5bd740), and the game waited.
- **SPU2 ENDX starts all set** (spu2.c): K2 reports ENDX to the game as voice-done flags.
- **Poll skip** (hw.c pollable): a DMA channel's CHCR read with STR clear no longer
  counts as a busy-wait. Several sceDmaSync/Send calls in a row read D1/D2_CHCR and the
  rule jumped every frame to the next vblank: 20 fps, and since the vblank handler
  flips the shown buffer by field, every 3rd frame was a cleared (black) buffer.
- IOP thevent 13/14 ReferEventFlagStatus (K2 IRX 83ca8).
- Debug aids: `POLL_STATS=1` (skipped time per register/ra), `SLEEP_LOG=<frame>`
  with `--log-sys 1`, `--log-iop` now logs every IOP->EE SifSetDma.

## The Loading stall after the opening movie (fixed 2026-12-13, kept for the trail)

Route: `PAD_SCRIPT="1700:start,1706:-"` skips the opening movie at frame ~1700.
The screen then shows "TENCHU FATAL SHADOWS / Loading" and never moves on
(checked to frame 3600). What is known:

- The main thread is not stuck: it sleeps at 137c68 and the VBON handler
  (fn 135770) wakes it every frame (`SLEEP_LOG=<frame>` with `--log-sys 1`
  logs every SleepThread/WakeupThread from that frame). So the Loading screen
  logic itself waits for something.
- The vblank handler also polls the game's file request (fn 1352e0; request
  block at 5bd780, status word 0 = 11/12/13). At frame 1900 the block holds
  status 13 and 0x4800, and the busy flag 9f20(gp) is 0.
- File requests go through a queue (slots at 5bdbc0, 8 x 128 bytes; worker
  thread 3, entry 1382b0; dispatcher fn 155430) to the K2SoundDriver RPC
  (sid 0x12345, send buffer 5be000, end callback 1561e0).
- K2's thread 4 (IRX 84818) is the music streamer: it refills from
  `\BIN\2.BIN` (lsn 1246538, 1.28 GB) with sceCdRead 16 + 256 sectors, over
  and over. No SPU key-ons at all so far (`spu2: 0 key-ons`): K2 plays no
  voice yet. A loading screen that waits for sound is a likely lead.
- The exit dump now lists INTC handlers with run counts, pending bits,
  in_intr and in_idle.

## State 2026-12-13 (afternoon): play, combat, widescreen

- Play route `work/route_play.txt` (route_walk2 + attacks, jumps, crouch, items to frame 13040):
  Rin fights a guard, dies, "Mission Failed", Quit, the save prompt. Exit 0, no warnings.
  Real time (silent): 0 slow frames in the level, 1 underrun, EE work 2.4 ms per frame.
- Syscall 0x63 (fn 138070, a0=15, result unused) answers 0 silently; MMI1 PADDUW/PSUBUW/
  PADDUH/PSUBUH added. A full route run now logs no warnings.
- **Widescreen** (tenchu.ini `widescreen=0|1|21:9|32:9`, Esc menu). The game has no option.
  - x aspect at 0x4fd8d4 (fn 12eef0 sets 1.0 once; view builders 12f5c0, 1f7160, 1f8970,
    1fe010 read it each frame). ws_sync (main.c, each vblank) writes 4/3 / ratio there,
    only over 1.0 or our own last value.
  - The main view's clip box width (`lui 0x4400` = 512.0f at 0x12f738, 3rd matrix of fn
    12f5c0) comes from ws_clip_width(): recomp_ee.py CONST_PATCH. Without it the sides are
    culled.
  - Where to look came from the PCSX2 community widescreen pnach for this disc (0.75 / 684.0).
  - Checked headless at 16:9 and 21:9 (frame 9450, more lanterns on the sides, no empty
    edges); 4:3 frames stay byte-identical. The HUD and menus stretch (as with the pnach).
  - The picture is wide only while VU1 runs (the 3D world: from frame ~8283 on the route);
    after 20 frames without VU1 it goes back to 4:3, so the title, menus, story pages and the
    save prompt keep their shape (main.c ws_sync, g_vu1_starts in vu.c). The game's 3D view
    setup (fn 12f5c0) also runs behind the title and menus, so it is no sign. Shape changes
    are logged ("ws: picture ...").
  - Not checked: in-engine cutscenes, 32:9, the shape switch in a real window.
- recomp_ee.py: WRC's HOOKS removed (none was a Tenchu function start). The hooks in use are listed at HOOKS.

- **Hanging strands (2026-12-22)**: 43 strands in mission 1 (gate posts, courtyard) are simulated on the EE in two
  scratchpad buffers (setup 0x131410, update 0x1318a0 or 0x130bf0, VIF1 list 0x1310d0; object +0x140 strands of 0x300
  bytes, +0x144 the asset). They are loaded by toSPR DMA in interleave mode (CHCR 0x109, 0x134e00), which hw.c did not
  do: nothing was moved, the save wrote leftovers over the strands, and grey striped sheets crossed the courtyard.

- **Flames in wide pictures (2026-12-22)**: the effect sprites (writer 0x14b650; flames, glows, fireflies) read only the
  y aspect 0x4fd8d8, so ws_sync does not narrow them; and squeeze_hud took one alone in its batch (flat, one depth) for
  HUD and pulled it off its candle. gs_gl.c scene_sprites goes by look: UV texture, depth tested and behind
  0x00ff0000, a four-corner strip with one depth = a scene sprite, narrowed about
  its own middle. The sky layer (depth 1) is wide already and was squeezed twice. A flame shining through the edge of a
  post in front of it is there at 4:3 too.

## Sound gaps with OpenGL (2026-12-23, issue 3)

- The player's log (240 Hz, OpenGL): 85 underruns, most with no slow frame near them. OpenGL swapped with interval 4, so
  a monitor at or just under 240.00 Hz set the game's speed: a missed refresh was never caught up, the 64 ms reserve
  refilled at ~2 ms/s, and the misses added up. Now interval 1 as on Vulkan; pace()'s timer catches up.
- At 60 Hz the swap is still the limit, so the resampler plays up to 1% slower while the averaged reserve is under 64 ms
  (never in a clean run: 0.07% at most).
- Simulated monitor, 110 s, gaps before -> after: 239.76 Hz with a miss a second 7 -> 0; 59.94 Hz with a miss every 4 s
  7 -> 1, every 8 s (90 s run) 1 -> 0. A 60 Hz monitor that misses one every second still runs dry (59 fps).

## Short stops of the whole game (2026-12-23)

- OpenGL, first run after an install (AMD): the driver builds its own version of the draw shader per blend on/off, depth
  attached or not, colour mask and target format (RGBA8 or the colour-wrap pass's RGBA32F), 0.23 to 0.34 s each at the
  first draw. gl_warm_up (gs_gl.c) draws one triangle with each of the 15 of mission 1 before the game starts: ~5 s once,
  10 ms later. To test a first run, start the exe from a folder it never ran in: the driver stores by path.
  A state of a later level that is not listed still stops the game once.
- A controller that connects: Windows takes 0.13 to 0.19 s to open it. All of SDL now runs on its own thread
  (sdlpad_win.c), polled about every 2 ms (50 ms without a pad); the game reads the last state.

- Vibration: 0x00146660(a0 player, a1 small, a2 large, a3 frames) is the game's request; it goes out from 0x005bd440.
  A normal hit asks for it only when the attacker (+0x1614 of the one hit) is player 1 (0x001d5710): no vibration when a
  guard hits her is the PS2 game's own design (19 scripted hits, 0 requests).

## Clearer menus and movies (2026-12-25)

- `layers_2d = scaled` is the default for new installs (an existing tenchu.ini keeps its value). `native` drew movies and
  menus with 224 lines; the movies have 480. Checked at 4x, OpenGL: logos, opening movie, title, main menu, tutorial
  pages, HUD of the swimming lesson: no seams, no shaking from field to field. Not checked: Vulkan, story pages, shop.
- The tutorial menu had plain red areas at both sides in wide pictures: a level runs hidden behind it, so VU1 runs and
  the picture went wide. Now 4:3 like the other menus (main.c ws_sync). The u16 at 0x0068a068 is the tutorial's state: 1 menu,
  2 pages, 4 lesson, 8 leaving (stays set). Do not use gp 0x00477904 (9) for it: mission cutscenes set it too (fn 0x00177550).
- Thin line at the right and bottom edges of movies with `scaled` (fixed 2026-12-26): the movie is 640 of its texture's 768
  texels, and smoothing at 4x read texel 640, old memory. gs_gl.c picture_clamp limits a picture that fills the screen
  exactly to the texels the console reads. `native` never had it.

## Text in wide pictures (2026-12-22)

- layers_2d = native draws flat pieces on whole console pixels. squeeze_hud first makes the HUD and pause text narrower
  (3/8 at 32:9), which left 3 pixels a letter: letters ran together. A batch it made narrower is now drawn at the 3D
  resolution instead (gs_gl.c `narrowed`). 4:3 and scale 1 are unchanged. A full-width piece in the same batch (657 of
  20,000 in mission 1) goes with it, as with layers_2d = scaled.
- To see it: GS_SHOT_WINDOW=1 with renderer = opengl and a window. The GS_SHOT pictures are 510x224, too coarse.

## God mode (2026-12-22)

- The character object starts 0x20 into its heap block (the offsets of "Autopilot" minus 0x20): +0x80 health,
  +0x84 full health, +0x88 health before the last hit, +0x1556 0 = player 1 (0x0017e930), +0x16f8 flags.
  Health bar: 0x00672138 now, 0x00672130 before.
- Every hit runs 0x001e7550 (a0 the one hit, f12 the damage). It tests bit 1 of +0x16f8: set = the hit takes no health
  and the bit is cleared. god_mode sets it for player 1 (HOOKS, pad.c pad_god_mode).
- Losses outside it: state 10 (0x0018cf60: 32 to 42 at 0x0018d79c, at least 20 frames apart; not identified), covered by
  the refill once a frame at 0x001dbbe0. A fall of more than 800 units over a pit or water (0x001dbbe0) sets health to 0:
  left alone on purpose. State 94 (0x001de3e0) does too, but 0x001ee7a0 starts it for player 1 only when she is dead.
- State n = entry n of the pointer table at +0x10 of the character's data (+0x1574); 0x0017d520(a0 character, a1 n).
- Score: a hit that takes health clears the byte 0x0068a278 (0x0028a070), worth 50 points at the end (0x0028a884). With god
  mode it stays set.
- Healing: 0x00224360 (f12 the amount, cut at full).

## RecompLauncher (2026-12-13)

- `launcher/` is WRC's generic PS2 launcher (ps2launcher.py, mkmanifest.py, mkrelease.py,
  release.sh, tests); `launcher/game.json` holds everything Tenchu-specific, and
  `python -I launcher/mkmanifest.py` writes `recomplauncher.json` from it.
- New in ps2launcher.py: an IOP module named `elf:<NAME>.IRX` is cut out of the ELF with
  tools/irxextract.py (Tenchu has no .IRX files on the disc).
- `vu_recipe.json` (tools/mkvurecipe.py): all 15 VU1 snapshots and the VU0 one are rebuilt from SLUS_211.29.
- WRC's intro skip (pad.c skip_intro) watched WRC's movie sectors in iop.c: removed there, so
  it can never press X in Tenchu. The setting is gone from the launcher profile.
- Checked offline (PS2L_CLANG = the RecompDev clang, project = a copy of the tracked files):
  prepare 35 s, generated EE/IOP/VU code identical to the dev build, SDL3.dll downloaded;
  the route through `ps2launcher.py run` gives frames 9400/9450 byte-identical to the
  reference (with the same memory card; an empty card goes to the Tutorial menu instead).
  test_ps2launcher.py: all passed.
- Test zip (TRY_RELEASE=1, runner python, WRC's work/pyembed): 11 MB; VirusTotal 0/67, every
  file inside 0/69 (2026-12-14).
- To publish: the user pushes the commits and tag v0.1.0; then `PY_EMBED_DIR=<embeddable
  Python> sh launcher/release.sh v0.1.0` and attach the zip to the GitHub release.

## High scales starved the sound (fixed 2026-12-14)

- Hand test through RecompLauncher: 8x and Match screen (7x on 3440x1440) gave underruns every
  8-10 frames. Cause: depth_to_colour (the depth fog) read the whole depth buffer back to the CPU
  every frame, converted it there and uploaded it: S^2 work, and the game thread waited for it.
- Now the resolve shader does it (mode 2 in wfs_src and shaders/gs_resolve.frag: u_tex is the
  depth texture, the flags ride in u_wrap: 4 swap, 8 aem, 16 fba, ta0 << 8, ta1 << 16; W from
  the mask). GS_Z2A_CPU=1 keeps the old path (and Z2A_DUMP).
- Checked: GPU = CPU byte for byte on OpenGL 2x, Vulkan 2x and 8x (route frames 9350-9450).
  Real time, Vulkan 8x, route to 9600: GPU 0 underruns, 3 frames over 17 ms, EE 2.5 ms per frame;
  CPU 418 underruns, 37 ms per frame.
- build.sh: gs_vk.c is rebuilt when gs_vk_spv.h changes (a stale object kept the old SPIR-V size,
  and Vulkan refused the shaders: "vk: draw shaders rejected").
- ee_eret logs 3 times only (Tenchu's handlers run eret every few frames: 2311 log lines in a
  short session).

## Modern-port items (2026-12-15)

Ported from WRC, Dave Mirra BMX 2 and Mat Hoffman 2 (see `docs/modern-port-status.md`): PlayStation names in our
menus, version in the window title, Copy log, `skip_intro` through `\BIN\OPE.BIN` (cdvd.c intro_mark, pad.c presses
Start), `%USERPROFILE%` in the log (log.c), pause on pad unplug, F12 screenshot (screenshot.c), log levels
(`log_level`, `--log-level`), monitor picker (`monitor`), crash files (`tenchu_crash.txt/.dmp/.ini`).

- Test runs: never run with `..\disc` as the game folder: the game enters it and reads and writes `tenchu.ini`,
  `tenchu.log` and the memory card there. `sh tools/mkgame.sh <name>` makes `work/<name>/game` (copies of SYSTEM.CNF,
  the ELF, IOPRP, irx, memcard); run from there with `--image "<path to the .iso>" .`.
- `PAD_UNPLUG_TEST=<frame>[,<frame>]` fakes a pad in slot 0 that goes (and comes back); `MENU_TEST` keys still reach
  a menu it opens.
- `--log-frames` is level 2 now (every timing line and the presents); `log_level = verbose` caps timing lines at 8 a
  second.

## Scripted mission 1 (2026-12-15)

`sh tools/route_run.sh <name> <frames> "<suffix>"` runs the route to mission 1 and then the suffix, headless, with
screenshots, a contact sheet and a report (warnings, underruns, slow frames) in `work/<name>/game`.

- Objective (briefing): "Go to the heart of the village. A new enemy awaits. Strike at them from the shadows."
- The fixed frame scripts tried did not finish it. Running forward from the start (`8300:lup,10300:-`) leaves the
  house and crosses the lantern courtyard (~frame 8540); a guard sees Rin, they fight, and her health falls from
  100 to 10 by ~10300 (run ended there). Crouched (`r1+lup`) she presses against the first wall and stays there. Guards move and react, so
  stealth kills need input that reads where they are: a memory-reading autopilot (as WRC's), or a save made by
  hand near the end. Rin's position is in "Autopilot (2026-12-15)" below.
- Found on the way: one VU1 program ran interpreted (a416a43465acffeb, from the courtyard fight; now recompiled);
  otherwise no warnings and no untranslated code in the logs; the play route's 49 screenshots are
  byte-identical with `GS_THREAD=0` and the default. `--turbo` runs open no sound output, so their underrun count
  says nothing: use `REALTIME=1`.

## Autopilot (2026-12-15)

`AUTOPILOT=1` (with PAD_SCRIPT only; pad.c `autopilot()`, which replaced the dead WRC car autopilot) plays player 1
after the script's last entry: `AUTOPILOT=1 sh tools/route_run.sh <name> <frames> ""`. It needs no suffix.
- Characters are heap blocks of 0x1800 bytes (+8 size 0x1800, +0xc 0x17a0), found by a RAM scan every 120 frames (every 30
  while Rin is missing, at once when her block changes);
  +0x20 the update function (0x00181650 Rin, 0x0019eae0 a guard; one more block, 0x00296500, sits at 0,0,0),
  +0x64 heading (facing (-sin, -cos) in x z), +0x70 position (y down, ~1 unit = 1 cm), +0xa0 health (float: Rin
  100, guards 30-35). Mission 1 has 14 guards.
- Camera: static struct at 0x004fcb90 (+0 eye, +0x20 forward, +0x40 look-at). The left stick is camera-relative:
  stick angle = wanted heading - camera yaw (lx = sin, ly = -cos); the right stick turns the camera.
- Camera object (heap, first word = its function 0x001f02f0, word -0x18 = 0x100): +0x40 look-at, +0x50 eye,
  +0xa8 yaw (radians). The right stick is cut to 8 steps (gp 0x47d870: -24176 rx .. -24173 ly, -24208 turn bits);
  rx adds table 0x364820[step] times a hold counter (+0xc5) to the yaw, so the turn speeds up; centred, the yaw
  eases 3.6% a frame towards Rin's heading (+0x54 of the player object at gp -23576) while she faces within 90 degrees of it. Pitch has
  no field: ry turns the eye vector, and the game eases the elevation back. The static struct above is a copy.
  Native mouse look (pad.c cam_look) writes the yaw and turns the eye with it; it holds the elevation after the first vertical move.
  The game's pointer to the object is 0x00477d18 (gp -23384; 0 after the camera ends, 0x001f2ef0); the stick tilts 20 degrees either way
  from the game's own 22.7 (2.7 to 42.7 in the open, 10.5 to 24.6 in the shrine); the mouse 3 to 69. cam_look writes only through it,
  once per camera run (HOOKS counts them; the static struct's eye is no sign: near walls it is pulled off the object's), and drops the hold when the camera ends, jumps or stands still
  (leaving a tutorial lesson keeps the same camera running behind the menu: 0x00477e0c is that menu while open).
  The player object's +0x70 & 0x1fff is the camera action (table 0x3645b0, 16 bytes each): 0 to 2 walking, 3 sneaking (R1), 8 to 14
  against a wall, 23 to 36 looking around. In 3, 5, 8 to 14, 20 and 21 the yaw goes 20% a frame to her heading, so a camera yaw does not
  last. Sneaking, the right stick turns her (0x0017ded0, 1.5 degrees a frame; the character's +0x1304 is the heading, +0x1550 the stick
  steps); pad.c sneak_stick and pad_sneak_turn (HOOKS) put the mouse's angle in there. Against a wall the mouse still does nothing.
- Behaviour: go for the nearest guard alive; within 220 units (and 200 in height) face it and tap Square (stealth kills from behind
  happen by themselves). Paths: A* over a 256x256 grid of 50-unit cells (x -3200..+9600, z -9600..+3200 from the
  start); nothing is known at first. A failed step (Rin backs off 15 frames) is retried with a running jump (X held
  8 frames from 45 units before the next cell's centre); failing twice it is a wall. A guard 200+ units above or
  below Rin in its cell is skipped 3600 frames.
  Steps that fail with a guard within 400 units (and 200 in height) do not count; walled in, the walls within 6
  cells are forgotten. Guard state is kept by block address; the target changes only for a guard 15% nearer.
- Result (ap_run8, 60000 frames, ~8 min headless; ap_run9 40000 the same): the 4 guards of the start yard (west,
  x ~400-900) are down by frame ~13000-15000, Rin at 79-93 health (48-100 in other runs). Then she is shut in: the ground she can reach (start
  house, west yard, a pocket at ~2600,-9050) has no exit at ground level, and running jumps (Rin rises up to ~240
  units) do not clear the fences. The
  other 10 guards stand at y -1000..-1600 east and south. Getting out needs the grappling hook (button not found:
  Circle, Triangle, L1, L2, R2, D-pad Up tapped or held showed no hook) or a route the owner knows.
- Limits: one map only (the grid and its walls are set once per run: a run into mission 2 needs a reset); Rin
  is the first block with her update function (a stale block after a mission retry is not checked).
- The player in mission 1 is Ayame, not Rin (the code's "Rin" names): chapter 1 is Ayame's; Rin is its boss
  (the 0x00296500 block). Owner's guide (GameFAQs, Son_Kain): from the west yard jump across the water to the
  southwest, climb the wall, run east along its top to an archway; later "grapple upwards" (Triangle: the view
  tilts up and the hook flies by itself ~55 frames later). Walking into the hut at the heart of the village
  starts the boss fight (to ~25 health), which ends the mission. Hook tries at the walls Ayame reaches (79 in one
  run) never lifted her, so the route is to be recorded by hand.
- Recorder: `AP_RECORD=<full path prefix>` (pad.c `ap_record`, any run, read once) writes every frame in a level
  (from within 30 frames of the character appearing) "frame x y z heading health buttons lx ly" to
  `<prefix>-<date>-<time>.txt`: one file per game start, opened in the first level; a retry or another level
  starts with a "# block <address> frame <n>" line. Each line is flushed.
  `work\Record mission 1 route.cmd` starts the game as the Play Tenchu shortcut does with recording to
  `work\routes\m1-*.txt`. A follow mode for the autopilot is next.
- `EE_DUMP_AT=<frame>,<frame>,...` (main.c, debug; frames in ascending order) writes EE RAM to ee_<frame>.bin
  in the game folder.

## Next

- Hand test (the user): window, pad, sound, widescreen.
- Widescreen: check cutscenes; perhaps keep the HUD at 4:3.
- Mission 1 beyond the first fight: a route that sneaks and does a stealth kill.

## Borderless window mode (2026-12-23, issue 3)

- `fullscreen = 2` (menu and launcher: "Window mode: Borderless"): the window is one row taller than the monitor.
  Fullscreen is also a borderless window, but of exactly the monitor's size, which a driver may take for exclusive
  fullscreen. Not proven on NVIDIA; the player's OpenGL log has 0.17 to 0.34 s stops where the window mode changes.
- The extra row is below the picture and black (`gsgl_extra_row`); it can lie on a monitor below. F12 leaves it out.
- F11 / Alt+Enter: a window, and back to the last of Fullscreen and Borderless. Big Picture still forces `fullscreen=1`.
- Checked: OpenGL, 8 frames identical to Fullscreen; Vulkan, the still pixels of the title screen identical.

## Speed on slow PCs (2026-12-23, report 228619)

- A slow laptop (Iris 6100) spent 13 ms of main game work a frame. Fewer cores are not the cause: one thread is.
- `gs.c`: IMAGE data goes to `xfer_data` in one call, not 16 bytes a call, and 16/8/4-bit pixels a row at a time.
- `ipu.c`: the FIFO is refilled only when there is something to do, 8 bytes are loaded at once, CSC input is copied by
  quadword, the IDCT does 8 sums side by side (same order of terms, so the same rounding), the colour conversion is SSE2.
- Measured (7800X3D, OpenGL 1x, no limit): intro 5.9 -> 4.1 ms a frame; level 1 on 2 cores 7.2 -> 5.0 s for 800 frames.
- Checked: old and new code give the same bytes and registers on random data; 190 game frames identical to v0.1.8.
- Next costs: `kernel.c` `pick()` and the yield syscall (19% of the intro's EE thread), `vif.c` (24% of the VU stage).

## Native movie decoder (2026-12-24)

- Sony's libmpeg drove the IPU a few bits at a time (22 M commands in the first 3500 frames) and did motion compensation
  in MMI code. Two of its functions now run natively in `ipu.c`, by HOOKS: 0x105c98 (`mpeg_picture`: the slices of one
  picture) and 0x10b928 (`mpeg_csc`: its colours). Headers, picture order, buffers, threads, demux and sound are the game's.
- The disc has 79 movies: all MPEG-2, 640x480 (one 640x512), progressive frame pictures with frame prediction and frame
  DCT. Only OPE.BIN has P and B pictures. Anything else goes to the library (exit log: "movie: n pictures by ...").
- The library averages the second direction of a B picture with a rounding slip (fn 0x108280, rows 2 to 16). Kept, so
  the pictures are the same bytes as the library's.
- `MPEG_NATIVE=0` turns it off, to compare.
- Damaged data: decoding goes on at the next slice, also after bad coefficients (the library gives that picture up).
- The game's water starts from the moment the movie ends: a skip press 2 frames later changes the water in the library
  build too. So pictures after a movie are compared between builds with the same movie code, not against older builds.

## Faster VIF unpacking (2026-12-24)

- `vif.c`: UNPACK loops with the element size fixed per format, the scan's position in closed form, DIRECT and MPG data
  passed on as blocks (it was one queued command per 16 bytes). Output is the same bytes: 1500 random streams, and a
  recorded feed of mission 1 (60 frames), old against new. NOPs take the short way unless `--log-vif` is on.

## All VU programs compiled (2026-12-24)
- The game has 4 VU1 programs (SLUS_211.29 file offsets in tools/mkvustates.py) and uploads them over each
  other without clearing: 15 possible states of VU1 code memory. 8 were recorded; play reached 3 more
  (150a789024951349 in the swimming lesson, a493033467744195 and 8e5c4e1193191672 late in play), which ran in the
  interpreter. mkvustates.py writes all 15 with every start point; no VU_RECORD route is needed.
- recomp_vu.py: states with the same reachable code share one function, and code after a jump that is always taken
  is no longer followed. 5 compiled programs (4 VU1, 1 VU0), 1.0 MB of C instead of 5.5 MB.
- VU0 (db16f92f325e41a6, 264 pairs, started by VCALLMS on the EE thread) is compiled too. It keeps all flag
  updates: the EE can read them. The interpreter stays as the fallback, and for VU_INTERP.
- Check without the game: tools/vutest.c (build line in the file). With the game: VU_CHECK=1 covers VU0 and VU1.

## Float results are cut, not rounded (2026-12-25)
- The PS2 FPU drops the extra bits of add, sub and mul (one guard bit in add and sub); divide and square root round to nearest.
  ee.h fpu_cut and fpu_align do the same. Before, all rounded to nearest.
- It shows in the animation clock (fn 0x142ce0, object +0x44): n * 0.01f, 335.99997 on a PS2 and 336 when rounded, compared
  with the length. Rounded, the stealth kill "Crossed Blades" ended 59 frames early; the kill camera (fn 0x221700) follows
  the animation's root (+0xb0), which then jumped 124 units, past Rin, for the last second.
- The kill camera picks its shots at random (weights, then a wall test), so two kills differ. PCSX2 is the reference:
  the root moves 394 frames after the kill starts and the camera ends 3 frames later. No kill here jumps now.
- VU0 and VU1 code still rounds to nearest (the hardware cuts there too); no fault known from it.

## In-game menu, new look (2026-12-27)

- menu.c draws a picture of the window's size (1440 lines at most): shapes itself, letters with GDI into a small bitmap.
  gs_gl.c menu_texture makes the texture again when the window's size changes. About 7 ms a change at 3440x1440.
- Tabs are ranges of the IT_ list (tab_first): a new row goes into its tab's range, with label, help, value_text, choice,
  set_default and (if saved) ini_key and ini_value.
- Up and Down go round inside a tab; only Esc or Circle leaves the rows. Left from Resume reaches the tabs (on_rail) too; Right or OK goes back.
  Esc or Circle goes back one level: rows, tabs, game (at once from Resume). Select+Start closes the menu from anywhere.
- Mouse: menu_on_mouse queues moves and clicks among the keys, mouse_act hits them against the same numbers the drawing
  uses (TOP, ROW, ...). MENU_TEST m<x>x<y> moves, c<x>x<y> clicks, r<x>x<y> right-clicks (the value before).
- L1/R1 or Q/E: tab. Triangle/Delete: the setting's default (recomplauncher.json's). Reset settings leaves the layouts.
- MENU_TEST also takes prev and next (tabs); up and down stay inside the tab. C_ACCENT is this game's colour.

## HD textures (2026-12-29)

- texpack.c/h and hdpack.py come from the WRC port. The name is a hash of the decoded level 0 pixels and size (texpack_hash).
- gs_gl.c: texture_from_memory sets the entry's hash (tc_last); the flush asks texpack_get and scales size, region and
  texel coordinates by K. mmin 8 = a pack picture: one image with its own mips, sampled by samplehd in the draw shader.
- Only palette textures get a hash: all the disc's are. True colour is a movie's picture (one route wrote 1,691).
- With a pack on, level 0 is decoded even for a batch drawn wholly from smaller mips (skip0): the name needs it.
- hdextract.py: K2Tx (ARC, STAGE, ELF) and "Activision PS2 MDL" (STAGE .SMP) hold all textures, no mips, nothing packed.
  Up to 2 more palettes may follow a K2Tx's first one (enemies in other clothes); no header field counts them.
  104 of 114 textures of a mission 1 run and 108 of 113 of chapter 2-1's have the same hash (then 111 with the palettes). The rest: leftover memory beside menu pages, run-time palettes.
- hdpack.py limit(): the model turned the menu's thin grey lines white; colours stay within 8 of the original's 3 x 3 range.
  match(): the model also made pictures 2 of 255 darker and a little bluer; each area gets its average back.
- The save (4468 bytes) can open every mission for a test, in a private copy: 18 tables of 20 mission ranks from 0xe8, 0xa4 apart,
  0xff = locked. The last 2 bytes are the xor of all 16-bit words before them, xor 0x3fc3.
- Pack run in all 17 mission entries (Vulkan, scale 4, 21:9): 408 to 730 MB, nothing dropped for the 2048 MB limit.
- Water that shakes (chapter 1 pond): the screen is copied to 128 x 112, drawn again as 224 shifted lines, and laid back over
  the water. Above scale 1 that copy was held to the PS2 sample points (u_snap): blocks and doubled outlines. At 32:9 one of its
  128 columns is 40 screen pixels, so plain smoothing still looked rough. A drawn picture that changes size is now read from all
  S x S samples (samplert), so the water keeps the picture's full detail. 1:1 copies are exact as before.
- The shake is chance: each of the 112 rows moves 0-16 of 512 pixels by itself, new every frame. Sharp, that is a zigzag, and 32:9
  made it 2.67 times wider. water_quads: a curve through the rows, and the shift keeps its 4:3 width (hud_factor).
- The stream's moving pattern is composed in 0x1800 first. With a pack it has S x S real detail, which the surface read at 1 of 16
  samples: target.hd and u_snap -1 read it all near, as before far away. Without a pack nothing changes there.
- Dark thin lines beside posts and rocks in water: the copy is empty (alpha 0, black) where they stand, and smoothing mixed that
  black in at the border (frame alpha is above 0x80, so the alpha test let it through). samplert leaves empty samples out.
- Stealth kills looked soft with a pack: every texture was replaced, but the game lays the last frame, slightly enlarged, half
  over each new one (512 wide, CT24, ABCD 0121 with FIX). `motion_blur = 0` (menu: Motion blur) leaves that draw out; 1 is the default.
- An arrow key no control is set to acts as the D-pad (cfg_arrow_free), so a remap cannot take the game's menus away.
