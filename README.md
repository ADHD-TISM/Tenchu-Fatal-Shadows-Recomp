# Tenchu: Fatal Shadows Recomp

> **Playable, still in testing.** Mission 1 has been played from start to finish
> and mission 2 in part, with sound and saving. The later missions are not
> checked yet (see below). Install it with
> [RecompLauncher](https://recomplauncher.com) from the
> [latest release](https://github.com/ADHD-TISM/Tenchu-Fatal-Shadows-Recomp/releases),
> or build it yourself from source. If the game reaches code that was not
> translated, it stops with a message.

A native Windows build of **Tenchu: Fatal Shadows** (PlayStation 2, USA,
SLUS-21129). The game's own program is translated to C and compiled for the
PC. It is not an emulator: the game code runs natively, and a small runtime
stands in for the PS2 hardware. Graphics run on your GPU through Vulkan or
OpenGL.

## How to play

1. Get [RecompLauncher](https://recomplauncher.com) and add this game from the
   [latest release](https://github.com/ADHD-TISM/Tenchu-Fatal-Shadows-Recomp/releases)
   (Settings > Bring Your Games > Pick a Folder, with the release zip unpacked).
2. Pick your own disc image: **Tenchu: Fatal Shadows, USA (SLUS-21129), version 1.00**,
   as an `.iso`, or a `.chd` that RecompLauncher turns into an `.iso` beside it.
3. Run the setup step with the download box ticked. It downloads the C compiler
   and this project's source (about 190 MB) and builds the game in about a minute.
4. Press Play. Settings are on the game's page and in the in-game menu (Esc).

**No game data is included.** You need your own copy of the game. The build
reads the code from your disc and generates the C sources on your PC.

## What works

Checked by hand and with scripted runs:

- Boot, logos, the opening movie, the title screen, the menus and the story
  pages, with music and voices. Memory card saves (files next to the game).
- Mission 1 (Hagakure Village), completed several times, and part of mission 2:
  running, jumping, sneaking, swimming, items, fighting, "Mission Failed" and
  its menu.
- 60 fps in real time in the level, on a fast PC.
- Keyboard and gamepads (Xbox, PlayStation, Switch and others through SDL 3,
  which the setup step downloads), with vibration, a dead zone setting and
  button remapping. See "Gamepads" below.
- Mouse look, and remapping of the keyboard and mouse.
- God mode, in the Esc menu.
- Widescreen 16:9, 21:9 and 32:9: a wider 3D view; menus and story pages keep
  their 4:3 shape. The in-game HUD and pause text keep their shape too.
- The opening movie plays on the first launch and is skipped after that
  (setting "Opening movie": after the first launch, always, never). The
  SEGA, K2 and FromSoftware logos always show.
- Internal resolution up to 8x, picture filters (FSR 1 among them), windowed,
  full screen or borderless, V-Sync.

Not checked yet: the rest of mission 2 and everything after it, bosses, the
other characters, two-player modes. If you get further, please open an issue
and say how it went.

## Gamepads

PlayStation pads (DualShock 4, DualSense) should work but are untested; please
report. Switch pads are untested too. Use the
[controller report](https://github.com/ADHD-TISM/Tenchu-Fatal-Shadows-Recomp/issues/new?template=controller-report.yml)
and attach `tenchu.log` ("Open log folder" in the Esc menu).

The recomp's menu (Esc, or Select+Start on one pad) names pad buttons as
PlayStation does, by their place on the pad: on an Xbox pad, Cross is A,
Circle is B, Square is X, Triangle is Y and Select is Back.

If a player's pad is unplugged (or its battery dies) during play, the game
pauses in the Esc menu. Plug it back in and choose Resume. A pad nobody used
for a minute does not pause the game.

The setup puts `SDL3.dll` next to the game. Without it (a build by hand, or a
failed download), only Xbox-style (XInput) pads work.

If a pad acts wrong when launched from Steam, turn off Steam Input for the game.

If your controller does nothing, some PCs show one pad twice (Steam Input, or
an adapter plus a cable). Set "Player 1 pad" in the Esc menu to Second gamepad
(`pad1 = gamepad2` in `tenchu.ini`; "Player 1 gamepad" in the launcher). A
pad in either of the first two slots can always open the Esc menu with
Select+Start, whatever these settings say.

## Mouse look

Click in the game window to turn the camera with the mouse. Esc or Alt+Tab lets
the mouse go. A tilt stays until you let the mouse go, move the right stick up
or down, or the game pauses. In `tenchu.ini`, `mouse_sens` sets the speed (1 to
50, default 4) and `mouse_look = 0` turns it off.

Both settings are also in the Esc menu under "Remap keyboard and mouse", with
every key. Left, right, middle and the two side mouse buttons can be bound
there (`mouse1` to `mouse5` in `tenchu.ini`). With mouse look on, they work
once a click in the window has caught the mouse. An arrow key that no
control uses still moves the choice in the game's menus.

## God mode

"God mode" in the Esc menu (`god_mode = 1` in `tenchu.ini`) keeps player 1's
health full. Hits still knock her back. Falling into a pit or deep water still
kills her. A hit does not cost the 50-point bonus for taking no damage. It is
off by default, and the setting is saved.

## Monitor

The window opens on the monitor set in the Esc menu ("Monitor": Auto,
Primary, or a monitor by its name) or in `tenchu.ini` (`monitor = auto`,
`primary`, or part of the monitor's name, such as `monitor = AW3418`). Auto
picks a 3440x1440 monitor, else a second monitor, else the primary one. A
monitor that is not connected falls back to the primary one. The change
applies at the next start.

## HD textures (experimental)

The game can draw larger pictures in place of its own textures. No pack comes
with it: textures are the game's art, so you make a pack from your own disc.
Packs made for PCSX2 do not work here.

1. Get the textures. Either run
   `python tenchurecomp/tools/hdextract.py <disc image> <game folder>` (needs
   numpy and Pillow), or set `texture_dump = 1` in `tenchu.ini` and play. They
   go to `textures\dump` in the game folder, one PNG each.
2. Put a PNG with the same name, 2, 4 or 8 times the size, into
   `textures\pack`. `python -I tenchurecomp/tools/hdpack.py <game folder>
   --upscaler <realesrgan-ncnn-vulkan.exe>` makes them all at 4 times.
3. Start the game. "HD textures" in the Esc menu (Display) switches the pack
   on and off.

`texture_memory` in `tenchu.ini` is the graphics memory in MB a pack may use
(2048; 64 to 16384). Lower it on a card with 4 GB or less. Movies stay as
they are.

"Motion blur" in the same menu is the original's blur in stealth kills, on by
default. Off keeps those scenes sharp (`motion_blur = 0` in `tenchu.ini`).

## Screenshots

F12 saves the picture at window resolution into the `screenshots` folder in
the game folder. It does nothing while the Esc menu is open. Steam's overlay
uses F12 for its own screenshots too.

## Logs and bug reports

The game writes `tenchu.log` in its folder and keeps the last 10. In the Esc
menu, "Copy log" puts this run's log (its last 1 MB) on the clipboard and
"Open log folder" shows the files. Your user folder is written as
`%USERPROFILE%`; folders outside it show as they are.

If the game crashes, it says so in a box and leaves `tenchu_crash.txt`, a
small `tenchu_crash.dmp` and `tenchu_crash.ini` (a copy of your settings)
next to the log. They stay on your PC; zip them and attach the zip to an
issue if you want to report the crash. The dump holds folder names (with
your user name) and pieces of the game's memory.

For a bug report, set "Log detail" to Verbose (`log_level = verbose` in
`tenchu.ini`), play until the problem shows, then attach `tenchu.log` ("Open
log folder"); Copy log holds only the last 1 MB. Set it back to Normal
afterwards.

## Building (developers)

Tools: Git Bash, Python 3, and clang (llvm-mingw).

1. Put `SLUS-21129 (1.00).iso` in the repository root.
2. Take `SYSTEM.CNF`, `SLUS_211.29` and `IOPRP300.IMG` from the image into `disc\`.
3. Cut out the IOP modules: `python -I tools/irxextract.py ../disc/SLUS_211.29 ../disc/irx` (from `tenchurecomp\`).
4. Recompile the sound driver: `python -I tools/recomp_iop.py ../disc/irx/K2SOUNDDRIVER.IRX k2snd 80000 gen_iop`.
5. Recompile the game and its VU programs: `sh regen.sh`.
6. Build: `EXE=build/tenchu.exe sh build.sh`.
   After updating an older checkout, run `sh regen.sh` first: old generated
   code does not fit the new runtime.
7. Run: `build/tenchu.exe ../disc`.

`launcher/` holds the RecompLauncher program (it does all of the above from the
player's disc). `tenchurecomp/NOTES.md` has the current state, the fixes made
so far and the next steps.

## Credits

The runtime started as a copy of the [WRC Recomp](https://github.com/ADHD-TISM/WRC-Recomp)
runtime. Third-party code is listed in `tenchurecomp/THIRD_PARTY_LICENSES.txt`.

Tenchu is a trademark of its owners. This project is not affiliated with or
endorsed by FromSoftware, SEGA, K2 or Sony.

## License

MIT, for the code in this repository only. See `LICENSE`.
