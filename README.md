# Tenchu: Fatal Shadows Recomp

A static recompilation of **Tenchu: Fatal Shadows** (PlayStation 2, USA, SLUS-21129)
to native Windows code. The game's MIPS code is translated to C ahead of time and
runs against a PC runtime (graphics, sound, pads, memory card).

**Status: very early. Not playable.** It boots through the memory card check, the
SEGA, FROM SOFTWARE and K2 logos, the opening movie, the title screen and menus,
creates a save file, and loads the first mission. Graphics in the level are still
wrong and nothing is tested by hand yet.

## You need your own game

This repository holds no game data. You need your own copy of the game as a disc
image: `SLUS-21129 (1.00).iso` (USA v1.00). Nothing from the game (code, modules,
movies, sound, textures) is in this repository or will be.

## Building (developers)

Tools: Git Bash, Python 3, and clang (the RecompDev toolchain).

1. Put `SLUS-21129 (1.00).iso` in the repository root.
2. Take `SYSTEM.CNF`, `SLUS_211.29` and `IOPRP300.IMG` from the image into `disc\`.
3. Cut out the IOP modules: `python -I tools/irxextract.py ../disc/SLUS_211.29 ../disc/irx` (from `tenchurecomp\`).
4. Recompile the sound driver: `python -I tools/recomp_iop.py ../disc/irx/K2SOUNDDRIVER.IRX k2snd 80000 gen_iop`.
5. Recompile the game: `sh regen.sh`.
6. Build: `EXE=build/tenchu.exe sh build.sh`.
7. Run: `build/tenchu.exe ../disc`.

`tenchurecomp/NOTES.md` has the current state, the fixes made so far and the next steps.

## Credits

The runtime started as a copy of the [WRC Recomp](https://github.com/ADHD-TISM/WRC-Recomp)
runtime. Third-party code is listed in `tenchurecomp/THIRD_PARTY_LICENSES.txt`.

Tenchu is a trademark of its owners. This project is not affiliated with or
endorsed by FromSoftware, SEGA, K2 or Sony.

## License

MIT, for the code in this repository only. See `LICENSE`.
