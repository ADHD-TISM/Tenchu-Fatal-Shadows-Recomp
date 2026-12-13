"""Extract IOP modules (IRX) embedded in an EE ELF.

Tenchu: Fatal Shadows ships no .IRX files on the disc: the game links its IOP
modules into SLUS_211.29 and loads them from EE memory. This finds each
embedded ELF (e_type 0xff80), cuts it at the end of its section headers or
program data, names it from its .iopmod section, and writes <outdir>/<NAME>.IRX.

    python -I tools/irxextract.py ../disc/SLUS_211.29 ../disc/irx
"""
import os
import re
import struct
import sys


def module_end(d, o):
    phoff, shoff = struct.unpack_from('<II', d, o + 0x1c)
    phentsize, phnum, shentsize, shnum = struct.unpack_from('<HHHH', d, o + 0x2a)
    end = shoff + shentsize * shnum
    for i in range(phnum):
        p = o + phoff + i * phentsize
        _, off, _, _, filesz = struct.unpack_from('<IIIII', d, p)
        end = max(end, off + filesz)
    for i in range(shnum):
        s = o + shoff + i * shentsize
        typ, = struct.unpack_from('<I', d, s + 4)
        off, size = struct.unpack_from('<II', d, s + 0x10)
        if typ != 8:  # NOBITS
            end = max(end, off + size)
    return end


def iopmod_name(m):
    shoff, = struct.unpack_from('<I', m, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', m, 0x2e)
    so, = struct.unpack_from('<I', m, shoff + shstrndx * shentsize + 0x10)
    for i in range(shnum):
        s = shoff + i * shentsize
        nm, = struct.unpack_from('<I', m, s)
        name = m[so + nm:m.index(b'\0', so + nm)]
        if name == b'.iopmod':
            off, = struct.unpack_from('<I', m, s + 0x10)
            # iopmod: moduleinfo, entry, gp, text, data, bss, attr(16), name
            n = m[off + 0x1a:m.index(b'\0', off + 0x1a)]
            return n.decode('ascii', 'replace'), struct.unpack_from('<H', m, off + 0x18)[0]
    return None, 0


def main():
    elf, out = sys.argv[1], sys.argv[2]
    d = open(elf, 'rb').read()
    os.makedirs(out, exist_ok=True)
    for mt in re.finditer(rb'\x7fELF', d):
        o = mt.start()
        if o == 0 or struct.unpack_from('<H', d, o + 16)[0] != 0xff80:
            continue
        m = d[o:o + module_end(d, o)]
        name, ver = iopmod_name(m)
        fname = (name or 'mod_%x' % o).upper().replace(' ', '_') + '.IRX'
        open(os.path.join(out, fname), 'wb').write(m)
        print('%08x  %7d bytes  %-24s v%x.%02x  -> %s' % (o, len(m), name, ver >> 8, ver & 0xff, fname))


if __name__ == '__main__':
    main()
