# Modern port status

Where the Tenchu: Fatal Shadows recomp stands against the shared modern-port checklist
(`MODERN_PORT_CHECKLIST.md`, kept outside this repo; WRC has a copy in `wrcrecomp/docs/modern-port-checklist.md`).
Section numbers match the checklist. Status as of 2026-12-15 (refreshed after the modern-port commits of that day): release v0.1.1 plus the commits
after it (not released). Taken from `runtime/`, `launcher/` and `NOTES.md`. "Not found" means a search did not find it, not that
it is proven absent. A section is done only when every acceptance item in the checklist passes; most items have
not been run.

| Mark | Meaning |
|------|---------|
| Done | Built and checked. |
| Partial | Some of the section exists. The "Missing" column lists the rest. |
| None | Not started, or not found. |
| Owner | Needs the owner's decision before anything is built. |

## P0

| # | Section | Status | Have | Missing |
|---|---------|--------|------|---------|
| 1 | Settings menu | Partial | Overlay menu (`menu.c`, Esc or Select+Start from one pad): widescreen, picture shape, filter, fullscreen, vsync, 3D resolution, monitor, menus and HUD, skip intro, volume, gamepad, vibration, dead zone, player 2, remap page, Open log folder, Copy log, About, Exit; pauses the game; settings saved on close; PlayStation names for pad buttons | Apply / Revert / Reset on every page (Mat Hoffman 2 has Undo and Reset); mouse use; rebindable open key and chord; Saves and Performance pages |
| 2 | Graphics API | Partial | Vulkan (default) and OpenGL; pipeline cache on disk (`vk_pipelines.bin`) | Direct3D 12 (Owner); NVIDIA and Intel checks; alt-tab, resize and hot-plug counts |
| 3 | Display and window | Partial | Windowed, borderless fullscreen (F11, Alt+Enter), vsync, `frame_limit`; monitor picker by the monitor's own name (`monitor` = auto, primary or a name; menu row), falling back to the primary one | Exclusive fullscreen (Owner); VRR and HDR not checked; `auto` still prefers a 3440x1440 monitor, as in Mat Hoffman 2 (Owner: keep?) |
| 4 | Resolution scaling | Partial | 1x to 8x and Match screen; filters smooth, nearest, bilinear, sharp bilinear, FSR 1; menus and HUD at 1x or at the 3D resolution (`layers_2d`); depth fog on the GPU at every scale | Seam checks at 1x, 2x, 4x, 8x not recorded; 4x at 3440x1440 frame rate not recorded |
| 5 | Widescreen | Partial | 16:9, 21:9, 32:9 Hor+ (x aspect and clip width); title, menus, story pages and save prompt stay 4:3 | HUD stretches (Owner: keep it at 4:3?); in-engine cutscenes and 32:9 not checked; FOV slider |
| 9 | Save files | Partial | Card folders on the host (`memcard\mc0`), staged writes, undo of deletes, the newest 3 card backups | A folder under the user profile (Owner: every recomp keeps `memcard` beside the game); import and export of card images; 50 kills mid-save not run |
| 10 | Controllers | Partial | Keyboard; SDL 3 pads with XInput as fallback; player 2; rumble; remap page (`padmap`); dead zone; PlayStation names in our menus (DualShock plan); the game pauses in the menu when a player's pad is unplugged; controller report form; README notes | A check with real pads (`work/hand-test-controllers.md`, local); PlayStation pads untested |
| 11 | Optimizations | Partial | 60 fps in real time in mission 1 (EE about 2.5 ms a frame); VU1 code recompiled; EE, VU and graphics threads; yield-loop skip for the movie player | Frame-time graph; 99th percentile record; Vulkan draw-recording thread and one-busy-thread-per-core (both in WRC after Tenchu was copied) |
| 13 | Skip intro (the P0 item) | Partial | `skip_intro` = `after_first` (default) / `always` / `never`: Start is pressed while `\BIN\OPE.BIN` streams (cdvd.c, pad.c); menu row and RecompLauncher choice | The SEGA, K2 and FromSoftware logo movies still show; after_first not run to the movie's end in a test; not tried by hand |
| 14 | Disc handling | Partial | `.iso` read by the launcher; `.chd` through RecompLauncher's plain copy; serial check; the Redump dump (size, CRC-32) listed in `game.json` | A hash check in our own launcher (Dave Mirra BMX 2 has one on `claude/release-next`); a distinct message for a modified dump |
| 15 | Logging and crashes | Partial | 10 logs (`tenchu.log`, `tenchu_prev.log`, `tenchu_2.log` to `tenchu_9.log`); the profile folder written as `%USERPROFILE%`; log levels (`log_level`, `--log-level`, RecompLauncher "Log detail"); "Open log folder", "Copy log"; on a crash `tenchu_crash.txt`, a small `tenchu_crash.dmp` and `tenchu_crash.ini` beside the log, and a box that names them | The crash files in a folder of their own (they sit beside the log); a copy button in the crash dialog; logs under the user profile (Owner, as for saves); the dump opened in a debugger not tried |
| 16 | Regression tests | Partial | `--turbo`, `PAD_SCRIPT` (with stick directions), `GS_SHOT`, `GS_SKIP`, `VU_CHECK`, scripted routes to mission 1 and through a fight | A replay per level or mode; a frame-time gate; runs are not fully repeatable yet |
| 17 | Config versioning | Partial | Version line, a backup before the first write of a new version, numbers clamped, unknown keys logged, atomic save | A config of each release loaded |
| 18 | Licences | Partial | MIT `LICENSE`; `tenchurecomp/THIRD_PARTY_LICENSES.txt` (Tenchu's name now); About page with the version and licences | Not seen by hand |

## P1 and P2

| # | Section | Status | Have | Missing |
|---|---------|--------|------|---------|
| 6 | Anti-aliasing | Partial | Supersampling through the 3D resolution | FXAA picture filter (WRC has one); SMAA, MSAA |
| 12 | Audio | Partial | Master volume | Music, effects and voice volumes; device picker |
| 13 | Quality-of-life | Partial | Clean Exit from the menu; F12 screenshot at window resolution (with the HUD, never the menu) | A screenshot without the HUD; fast-forward key |
| 19 | Packaging and updates | Partial | Release zip with its own Python, RecompLauncher manifest (opening movie and log detail choices added), settings and saves kept across updates, the version on the About page, in the window title and in the log | An update check (Owner) |
| 20 | Linux and Steam Deck | None | — | A tested Linux or Proton run |
| 29 | Platform integration | None | — | Achievements (Owner) |
| 7, 8, 21–28 | ReShade, RT, latency, patch database, textures, localization, mods, photo mode, frame generation, online | None | — | — |

## Play coverage

- Scripted: boot, logos, opening movie, title, Initial Settings, a new save, story pages, Item Select, mission 1
  (Hagakure Village) to the first fight, "Mission Failed", the save prompt.
- By hand (owner, once): the same through RecompLauncher.
- Not done: past the first fight of mission 1, other missions and characters, cutscenes in levels, two players.

## Work list

Done 2026-12-15 (see `git log 16d775a..` for the commits): PlayStation names, README gamepad notes,
controller report form, version in the title, Copy log, skip intro, user folder masked, pause on unplug, F12
screenshot, log levels, monitor picker, crash report files, licence file name.

Next, no decision needed:

1. Controllers (10): the owner's hand test with 2 Xbox pads (`work/hand-test-controllers.md`, local, not in the repo).
2. Anti-aliasing (6): WRC's FXAA picture filter.
3. Settings menu (1): Undo changes and Reset to defaults (Mat Hoffman 2 aac0b6d).
4. Disc handling (14): the Redump compare in our launcher (Dave Mirra BMX 2 3314c9d).

Owner decisions: HUD at 4:3, saves and logs under the user profile, Direct3D 12, exclusive fullscreen, update check,
the 3440x1440 preference of monitor `auto`,
achievements.
