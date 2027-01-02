"""The game's textures straight from the disc image, without playing (SLUS-21129). Needs numpy and Pillow.

    python hdextract.py <disc image> <game folder>

Writes <game folder>\\textures\\dump\\<hash>.png as texture_dump = 1 does, for hdpack.py, and textures\\index.csv (which
file each came from). About 9 in 10 of what the game draws: a texture it changes or puts together while running
(some menu pages) only comes from texture_dump = 1. The pictures are the game's art: they stay on your PC.
"""
import os
import sys

# tools/dis.py would stand in for Python's own dis module, which numpy needs
sys.path[:] = [p for p in sys.path if os.path.abspath(p or ".") != os.path.dirname(os.path.abspath(__file__))]

import csv
import re
import struct
from multiprocessing import Pool

import numpy as np
from PIL import Image

MDL = b"Activision PS2 MDL V.00\0"
# CSM1: an 8-bit index reads CLUT position with bits 3 and 4 swapped
CSM1 = np.array([(i & 0xE7) | ((i & 8) << 1) | ((i & 16) >> 1) for i in range(256)])


def iso_files(f):
    end, seen = os.fstat(f.fileno()).st_size, set()

    def read(lba, n):
        f.seek(lba * 2048)
        return f.read(n)

    def walk(lba, size, prefix):
        if lba in seen:   # a folder inside itself
            raise SystemExit("the disc image is damaged: its folders form a loop")
        seen.add(lba)
        if lba * 2048 + size > end:
            raise SystemExit("the disc image is cut off or damaged: a folder runs past its end")
        d, i = read(lba, size), 0
        while i < len(d):
            n = d[i]
            if not n:
                i = (i // 2048 + 1) * 2048
                continue
            r = d[i:i + n]
            if n < 34 or len(r) < n or 33 + r[32] > n:
                raise SystemExit("the disc image is damaged: a folder entry is cut off")
            i += n
            ext, length = struct.unpack_from("<I", r, 2)[0], struct.unpack_from("<I", r, 10)[0]
            name = r[33:33 + r[32]]
            if name in (b"\0", b"\1"):
                continue
            if ext * 2048 + length > end:
                raise SystemExit("the disc image is cut off or damaged: a file runs past its end")
            path = prefix + name.decode().split(";")[0]
            if r[25] & 2:
                yield from walk(ext, length, path + "/")
            else:
                yield path, ext, length

    pvd = read(16, 2048)
    if pvd[1:6] != b"CD001":
        raise SystemExit("not an ISO9660 image")
    yield from walk(struct.unpack_from("<I", pvd, 158)[0], struct.unpack_from("<I", pvd, 166)[0], "")


def unswizzle8(data, w, h):
    """Pixels the game uploads as CT32 (w/2 x h/2) and draws as T8: runtime/gs_mem.c has the same layouts.
    None when the size does not cover the same memory both ways."""
    blk32 = np.array([[0, 1, 4, 5, 16, 17, 20, 21], [2, 3, 6, 7, 18, 19, 22, 23],
                      [8, 9, 12, 13, 24, 25, 28, 29], [10, 11, 14, 15, 26, 27, 30, 31]])
    col32 = np.array([[0, 1, 4, 5, 8, 9, 12, 13], [2, 3, 6, 7, 10, 11, 14, 15]])
    y, x = np.mgrid[0:h // 2, 0:w // 2]  # gs_addr32
    block = ((y >> 5) * max(1, w // 128) + (x >> 6)) * 32 + blk32[(y >> 3) & 3, (x >> 3) & 7]
    words = block * 64 + ((y >> 1) & 3) * 16 + col32[y & 1, x & 7]
    vram = np.zeros((int(words.max()) // 2048 + 1) * 8192, np.uint8)
    src = np.frombuffer(data, np.uint8).reshape(h // 2, w // 2, 4)
    for k in range(4):
        vram[words * 4 + k] = src[:, :, k]
    y, x = np.mgrid[0:h, 0:w]  # gs_addr8
    block = ((y >> 6) * max(1, w // 128) + (x >> 7)) * 32 + blk32[(y >> 4) & 3, (x >> 4) & 7]
    col, r = (y >> 2) & 3, y & 3
    word = col32[r & 1, (x & 7) ^ ((((r >> 1) ^ col) & 1) << 2)]
    at = block * 256 + col * 64 + word * 4 + (r >> 1) + ((x >> 3) & 1) * 2
    if not np.array_equal(np.unique(at), (np.unique(words)[:, None] * 4 + np.arange(4)).ravel()):
        return None
    return vram[at].tobytes()


def decode(data, clut, w, h, bpp):
    """Linear indexed pixels + CT32 CLUT -> (h, w) array of u32 RGBA."""
    pal = np.frombuffer(clut, "<u4")
    idx = np.frombuffer(data, np.uint8)
    if bpp == 8:
        return pal[CSM1][idx[:w * h]].reshape(h, w)
    idx = np.stack([idx & 15, idx >> 4], axis=1).reshape(-1)  # low nibble first
    return pal[idx[:w * h]].reshape(h, w)


def variants(data, clut, w, h, bpp):
    """(palette number, pixels) as the game may have them in VRAM. 0: the file's palette.
    1: pure black made transparent, which the game does to some textures at run time.
    A texture that is not a power of two is drawn from the next one up; the rest is taken
    to be zeroed VRAM, i.e. palette entry 0."""
    pal = np.frombuffer(clut, "<u4")
    keyed = np.where(pal & 0xFFFFFF, pal, 0).astype("<u4")
    size = 1 << (w - 1).bit_length(), 1 << (h - 1).bit_length()
    for palno, p in enumerate((pal, keyed)):
        if palno and np.array_equal(p, pal):
            continue
        pix = decode(data, p.tobytes(), w, h, bpp)
        if size != (w, h):   # the GS only draws from powers of two
            pad = np.full((size[1], size[0]), p[0], "<u4")
            pad[:h, :w] = pix
            pix = pad
        yield palno, pix


def tex_hash(pix):
    """The port's hash over w, h and the RGBA32 pixels."""
    h, w = pix.shape
    x = 0xCBF29CE484222325 ^ ((w << 32) | h)
    for p in pix.ravel().tolist():
        x = ((x ^ p) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
        x ^= x >> 29
    return x or 1


def is_palette(b, size):
    """Does b look like a palette: no alpha above the GS's 1.0 (0x80), and at least half of them opaque?"""
    alpha = b[3::4]
    return len(b) == size and max(alpha) <= 0x80 and alpha.count(b"\x80") * 2 >= len(alpha)


def find_textures(d):
    """Yield (offset, w, h, bpp, pixel bytes, clut bytes, palette number). No format here carries mips."""
    # K2Tx: magic, data off, CLUT off, end, u16 w, h, u32 0, u16 id, u16 type (5 = T8, 4 = T4),
    # u16 layout at +28 (2 = pixels swizzled for a CT32 upload)
    for m in re.finditer(b"K2Tx", d):
        o = m.start()
        if o + 30 > len(d):
            continue
        data, clut, end, w, h, _, _, kind = struct.unpack_from("<IIIHHIHH", d, o + 4)
        bpp = {5: 8, 4: 4}.get(kind)
        if not bpp or not w or not h or o + end > len(d) or (clut - data) * 8 != w * h * bpp \
                or end - clut != 4 << bpp:
            print("  skipped K2Tx at 0x%x: w=%d h=%d type=%d" % (o, w, h, kind))
            continue
        pixels = d[o + data:o + clut]
        if struct.unpack_from("<H", d, o + 28)[0] == 2:
            if w % 2 or h % 2:   # a CT32 pixel carries 2 x 2 of them
                print("  skipped K2Tx at 0x%x: swizzled with an odd size" % o)
                continue
            if bpp == 8:
                pixels = unswizzle8(pixels, w, h)
                if pixels is None:
                    print("  skipped K2Tx at 0x%x: swizzled %dx%d" % (o, w, h))
                    continue
            else:
                print("  K2Tx at 0x%x: swizzled T4, not handled, taken as linear" % o)
        # more palettes may follow the first one (enemies in other clothes); nothing in the header counts them
        size, n = 4 << bpp, 0
        while n == 0 or is_palette(d[o + clut + n * size:o + clut + (n + 1) * size], size):
            c = o + clut + n * size
            yield o, w, h, bpp, pixels, d[c:c + size], n
            n += 1
    # MDL: u32 count at +0x24, texture section at +0x28: count x (1024-byte CLUT,
    # 128-byte descriptor: +0x38 pixel offset from the entry, +0x3e/f log2 w/h, +0x40 size), then pixels
    for m in re.finditer(re.escape(MDL), d):
        o = m.start()
        count, section = struct.unpack_from("<II", d, o + 0x24) if o + 0x2C <= len(d) else (0, 0)
        base = o + section
        if not count or base + count * 0x480 > len(d):
            print("  skipped MDL at 0x%x: its texture table runs past the file" % o)
            continue
        for i in range(count):
            e = base + i * 0x480
            off, _, _, tw, th, size = struct.unpack_from("<IBBBBI", d, e + 0x438)
            w, h = 1 << tw, 1 << th
            bpp = 8 if size == w * h else 4 if size * 2 == w * h else None
            if not bpp or e + off + size > len(d):
                print("  skipped MDL texture at 0x%x #%d: w=%d h=%d size=%d" % (o, i, w, h, size))
                continue
            clut = d[e:e + (4 << bpp)]
            yield e + off, w, h, bpp, d[e + off:e + off + size], clut, 0


def work(job):
    iso, out, path, lba, size = job
    with open(iso, "rb") as f:
        f.seek(lba * 2048)
        d = f.read(size)
    rows, seen = [], set()
    for off, w, h, bpp, data, clut, number in find_textures(d):
        for palno, pix in variants(data, clut, w, h, bpp):
            key = "%016x" % tex_hash(pix)
            rows.append((key, pix.shape[1], pix.shape[0], "T%d/CT32" % bpp, path, "0x%x" % off, number, palno))
            name = os.path.join(out, key + ".png")
            if key not in seen and not os.path.exists(name):   # another worker's, or texture_dump's: the same picture
                rgba = np.ascontiguousarray(pix).view(np.uint8).reshape(*pix.shape, 4)
                Image.fromarray(rgba, "RGBA").save(name + ".%d" % os.getpid(), "PNG")
                try:
                    os.replace(name + ".%d" % os.getpid(), name)
                except PermissionError:   # Windows, when another worker is just writing the same picture
                    if not os.path.exists(name):
                        raise
                    os.remove(name + ".%d" % os.getpid())
            seen.add(key)
    return rows


def self_check():
    pix = np.array([[1, 2], [3, 4]], "<u4")
    x = 0xCBF29CE484222325 ^ (2 << 32 | 2)
    for p in (1, 2, 3, 4):
        x = (x ^ p) * 0x100000001B3 % 2 ** 64
        x ^= x >> 29
    assert tex_hash(pix) == x
    ramp = (np.arange(128 * 64) % 251).astype(np.uint8).tobytes()
    assert sorted(unswizzle8(ramp, 128, 64)) == sorted(ramp)  # a permutation, nothing lost
    assert unswizzle8(bytes(4), 2, 2) is None and unswizzle8(bytes(130 * 128), 130, 128) is None
    clut = np.arange(256, dtype="<u4").tobytes()
    k2 = struct.pack("<4sIIIHHIHHHH", b"K2Tx", 32, 36, 1060, 2, 2, 0, 1, 5, 0, 7) + bytes(4) + b"\1\2\3\x80" * 512 + b"\xff" * 1024
    assert [t[6] for t in find_textures(k2)] == [0, 1]   # two palettes, then something else
    assert decode(bytes([8, 16, 1, 0]), clut, 2, 2, 8).tolist() == [[16, 8], [1, 0]]
    got = list(variants(bytes([1, 0, 1]), np.array([0x80000000, 0x80000005] + [0] * 254, "<u4").tobytes(), 3, 1, 8))
    assert [(n, p.shape) for n, p in got] == [(0, (1, 4)), (1, (1, 4))]
    assert got[1][1].tolist() == [[0x80000005, 0, 0x80000005, 0]]
    assert decode(bytes([0x21]), clut[:64], 2, 1, 4).tolist() == [[1, 2]]


def main():
    self_check()
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    iso, tex = sys.argv[1], os.path.join(sys.argv[2], "textures")
    out = os.path.join(tex, "dump")
    os.makedirs(out, exist_ok=True)
    with open(iso, "rb") as f:
        jobs = [(iso, out, p, l, s) for p, l, s in iso_files(f)
                if p.startswith(("ARC/", "STAGE/", "CSLBIN/", "SLUS_"))]
    with Pool(min(8, os.cpu_count() or 1)) as pool:
        results = pool.map(work, jobs, chunksize=1)
    rows = [r for part in results for r in part]
    with open(os.path.join(tex, "index.csv"), "w", newline="") as f:
        c = csv.writer(f)
        c.writerow(("hash", "w", "h", "format", "source", "offset", "palette", "black_clear"))
        c.writerows(rows)
    print("%d textures, %d unique" % (len(rows), len({r[0] for r in rows})))


if __name__ == "__main__":
    main()
