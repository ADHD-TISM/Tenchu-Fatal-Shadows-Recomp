# Modern port status

Where the Tenchu: Fatal Shadows recomp stands against the shared modern-port checklist
(`MODERN_PORT_CHECKLIST.md`, kept outside this repo; WRC has a copy in `wrcrecomp/docs/modern-port-checklist.md`).
Section numbers match the checklist. Status as of 2026-12-15: release v0.1.1 plus the commits after it (not
released). Taken from `runtime/`, `launcher/` and `NOTES.md`. "Not found" means a search did not find it, not that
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
| 1 | Settings menu | Partial | Overlay menu (`menu.c`, Esc or Select+Start from one pad): widescreen, picture shape, filter, fullscreen, vsync, 3D resolution, menus and HUD, volume, gamepad, vibration, dead zone, player 2, remap page, Open log folder, About, Exit; pauses the game; settings saved on close | Apply / Revert / Reset on every page; mouse use; rebindable open key and chord; Saves and Performance pages. The "Skip intro movie" row changes a setting that does nothing in Tenchu (see 13) |
| 2 | Graphics API | Partial | Vulkan (default) and OpenGL; pipeline cache on disk (`vk_pipelines.bin`) | Direct3D 12 (Owner); NVIDIA and Intel checks; alt-tab, resize and hot-plug counts |
| 3 | Display and window | Partial | Windowed, borderless fullscreen (F11, Alt+Enter), vsync, `frame_limit` | Monitor picker by name: the window goes to any 3440x1440 monitor, else any non-primary one (the developer's own set-up); exclusive fullscreen (Owner); VRR and HDR not checked |
| 4 | Resolution scaling | Partial | 1x to 8x and Match screen; filters smooth, nearest, bilinear, sharp bilinear, FSR 1; menus and HUD at 1x or at the 3D resolution (`layers_2d`); depth fog on the GPU at every scale | Seam checks at 1x, 2x, 4x, 8x not recorded; 4x at 3440x1440 frame rate not recorded |
| 5 | Widescreen | Partial | 16:9, 21:9, 32:9 Hor+ (x aspect and clip width); title, menus, story pages and save prompt stay 4:3 | HUD stretches (Owner: keep it at 4:3?); in-engine cutscenes and 32:9 not checked; FOV slider |
| 9 | Save files | Partial | Card folders on the host (`memcard\mc0`), staged writes, undo of deletes, the newest 3 card backups | A folder under the user profile (Owner: every recomp keeps `memcard` beside the game); import and export of card images; 50 kills mid-save not run |
| 10 | Controllers | Partial | Keyboard; SDL 3 pads with XInput as fallback; player 2; rumble; remap page (`padmap`); dead zone; player 2's plug and unplug logged (player 1 only with `--log-pad`) | PlayStation names in the menus (DualShock plan); pause on unplug; a check with real pads |
| 11 | Optimizations | Partial | 60 fps in real time in mission 1 (EE about 2.5 ms a frame); VU1 code recompiled; EE, VU and graphics threads; yield-loop skip for the movie player | Frame-time graph; 99th percentile record; Vulkan draw-recording thread and one-busy-thread-per-core (both in WRC after Tenchu was copied) |
| 13 | Skip intro (the P0 item) | None | `skip_intro` key and menu row, copied from WRC | The hook watched WRC's movie sectors and was removed, so the setting does nothing. Needs a Tenchu hook (the opening movie `BIN\OPE.BIN` skips with Start) |
| 14 | Disc handling | Partial | `.iso` read by the launcher; `.chd` through RecompLauncher's plain copy; serial check; the Redump dump (size, CRC-32) listed in `game.json` | A hash check in our own launcher (Dave Mirra BMX 2 has one on `claude/release-next`); a distinct message for a modified dump |
| 15 | Logging and crashes | Partial | 10 logs (`tenchu.log`, `tenchu_prev.log`, `tenchu_2.log` to `tenchu_9.log`); minidump `tenchu_crash.dmp` and crash dialog; "Open log folder" | Log levels; "Copy log"; user names stripped from paths; the dump, log and settings in one crash folder; a copy button in the crash dialog; logs under the user profile (Owner, as for saves) |
| 16 | Regression tests | Partial | `--turbo`, `PAD_SCRIPT` (with stick directions), `GS_SHOT`, `GS_SKIP`, `VU_CHECK`, scripted routes to mission 1 and through a fight | A replay per level or mode; a frame-time gate; runs are not fully repeatable yet |
| 17 | Config versioning | Partial | Version line, a backup before the first write of a new version, numbers clamped, unknown keys logged, atomic save | A config of each release loaded |
| 18 | Licences | Partial | MIT `LICENSE`; `tenchurecomp/THIRD_PARTY_LICENSES.txt`; About page with the version and licences | The licence file's first line names WRC; not seen by hand |

## P1 and P2

| # | Section | Status | Have | Missing |
|---|---------|--------|------|---------|
| 6 | Anti-aliasing | Partial | Supersampling through the 3D resolution | FXAA picture filter (WRC has one); SMAA, MSAA |
| 12 | Audio | Partial | Master volume | Music, effects and voice volumes; device picker |
| 13 | Quality-of-life | Partial | Clean Exit from the menu | Screenshot key; fast-forward key |
| 19 | Packaging and updates | Partial | Release zip with its own Python, RecompLauncher manifest, settings and saves kept across updates, the version on the About page | Version in the window title (the log has it); an update check (Owner) |
| 20 | Linux and Steam Deck | None | — | A tested Linux or Proton run |
| 29 | Platform integration | None | — | Achievements (Owner) |
| 7, 8, 21–28 | ReShade, RT, latency, patch database, textures, localization, mods, photo mode, frame generation, online | None | — | — |

## Play coverage

- Scripted: boot, logos, opening movie, title, Initial Settings, a new save, story pages, Item Select, mission 1
  (Hagakure Village) to the first fight, "Mission Failed", the save prompt.
- By hand (owner, once): the same through RecompLauncher.
- Not done: past the first fight of mission 1, other missions and characters, cutscenes in levels, two players.

## Work list

No-decision items, in order. Each comes from the nearest relative (WRC, then Dave Mirra BMX 2, then Mat Hoffman 2).

1. Controllers (10): PlayStation names, README lines, issue form, hand-test sheet.
2. Packaging (19): version in the window title.
3. Logging (15): user names stripped, log levels, Copy log, crash folder and dialog.
4. Quality-of-life (13): screenshot key.
5. Display (3): monitor picker by name.
6. Controllers (10): pause on unplug.
7. Skip intro (13): a Tenchu hook, or hide the row.
8. Licences (18): the file's first line.

Owner decisions: HUD at 4:3, saves and logs under the user profile, Direct3D 12, exclusive fullscreen, update check,
achievements.
