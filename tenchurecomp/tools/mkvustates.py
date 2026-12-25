#!/usr/bin/env python3
"""Write every VU micro memory state Tenchu can have to gen_vu/, from the game's own file.

    python -I tools/mkvustates.py ../disc/SLUS_211.29 gen_vu
    python -I tools/recomp_vu.py gen_vu/vu1_rec.h gen_vu/vu[01]_*.bin
    python -I tools/mkvurecipe.py gen_vu vu_recipe.json ../disc/SLUS_211.29

The game uploads four VU1 programs over each other without clearing the memory, so
VU1 code has 15 states (which programs, in which order). A run always starts in the
program uploaded last. VU_RECORD saw 8 of the states; play reached 3 more, which then
ran in the interpreter. VU0 has one program, uploaded once.
"""
import os, sys

# (micro memory offset, file offset, bytes) of each MPG upload, and the starts: MSCAL
# targets, jump tables, JR targets, and the pair after each program end (MSCNT)
VU1 = {
    "A": ([(0, 0x2e8298, 0x238)], [*range(0, 0x180, 0x10), 0x180, 0x1d0, 0x1e0]),
    "B": ([(0, 0x2e8508, 0x800), (0x800, 0x2e8d10, 0x800), (0x1000, 0x2e9518, 0x358)], [0, 0x20, 0x9f8]),
    "C": ([(0, 0x2e98a8, 0x800), (0x800, 0x2ea0b0, 0x800), (0x1000, 0x2ea8b8, 0x180)], [0, 0x4c8, 0x780]),
    "D": ([(0, 0x2eaa58, 0x800), (0x800, 0x2eb260, 0x800), (0x1000, 0x2eba68, 0x6e0)],
          [*range(0, 0x180, 0x10), 0x1b8, 0x410, 0x650, 0x810, 0x9e8, 0xce8]),
}
VU0 = ([(0, 0x1ad590, 0x800), (0x800, 0x1add98, 0x40)], [*range(0, 0xb0, 0x10), 0x570])   # 0x570: a JALR target


def fnv(code):   # runtime/vu.c hash_mem
    h = 0xcbf29ce484222325
    for i in range(0, len(code), 8):
        h = ((h ^ int.from_bytes(code[i:i + 8], "little")) * 0x100000001b3) & (2**64 - 1)
    return h


def main(elf, out):
    with open(elf, "rb") as f:
        d = f.read()

    def upload(code, prog):
        c = bytearray(code)
        for vu, at, n in prog[0]:
            c[vu:vu + n] = d[at:at + n]
        return bytes(c)

    last = {}                       # state -> the program uploaded last
    work = [bytes(0x4000)]
    while work:
        state = work.pop(0)
        for name in VU1:
            new = upload(state, VU1[name])
            if new not in last:
                last[new] = name
                work.append(new)
            assert last[new] == name, "one state with two last programs"
    states = [(1, c, VU1[n][1]) for c, n in last.items()] + [(0, upload(bytes(0x1000), VU0), VU0[1])]
    os.makedirs(out, exist_ok=True)
    for unit, code, pcs in states:
        base = os.path.join(out, "vu%d_%016x" % (unit, fnv(code)))
        with open(base + ".bin", "wb") as f:
            f.write(code)
        with open(base + ".pcs", "w", newline="\n") as f:
            f.write("".join("%04x\n" % p for p in sorted(pcs)))
    print("%d VU1 states and %d VU0 state -> %s" % (len(last), 1, out))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(*sys.argv[1:])
