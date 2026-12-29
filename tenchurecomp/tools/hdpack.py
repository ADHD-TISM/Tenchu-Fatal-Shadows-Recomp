"""Make an HD texture pack from a texture dump.

    python -I hdpack.py <game folder> --upscaler "C:\\path\\realesrgan-ncnn-vulkan.exe" [--model realesrgan-x4plus]

Reads <game folder>\\textures\\dump\\<hash>.png (tenchu.ini texture_dump = 1) and writes textures\\pack\\<hash>.png at
4 times the size. Pictures already in the pack are left alone, so hand-made ones stay and a second run only does
the new ones. The upscaler is run once over a folder: <upscaler> -i <in> -o <out> -n <model> -s 4.

What each picture goes through:
 - transparent pixels take their neighbours' colour, so the upscaler does not pull their hidden colour into edges;
 - a border, cut off again afterwards: from the opposite side in a direction the picture repeats, so tiles have
   no seams; else the edge repeated, so the far side does not leak into it;
 - the original's fine grain is added back (--grain), since the model removes it from gravel and rock;
 - each area gets the original's average colour back, since the model shifts it;
 - no colour goes past the original's range around it, so thin grey lines do not turn white;
 - alpha is enlarged separately, linearly, so it never passes its old values (the model never sees it).

textures\\keep.txt lists hashes (one a line) that must not be redrawn by a model, such as faces and logos: they are
enlarged by plain bicubic resampling. --plain does that for every picture (no upscaler needed).

Standard library only. The pack is made from the game's art: it stays on your PC.
"""
import argparse, collections, concurrent.futures, hashlib, os, shlex, shutil, struct, subprocess, sys, tempfile, zlib

K = 4           # the size factor (texpack.c accepts 2, 4, 8)
PAD = 16        # wrapped border, in original pixels
GRAIN = 0.7     # how much of the original's fine grain goes back over the model's picture
MARGIN = 8      # how far a colour may pass the original pixels around it
BLEED = 8       # passes that carry colour into fully transparent pixels
MAX_SRC = 1024          # a dumped texture is 1024 wide or tall at most (the GS limit)
MAX_OUT = (MAX_SRC + 2 * PAD) * K   # the upscaler's picture of the largest padded dump
WORKER_MEMORY = 1 << 30 # memory one worker may need for the largest picture (pure Python lists of floats)


def load_png(path, max_side=MAX_OUT):
    """The bytes of a PNG file, read once. The header comes first: the sides and the file size it allows are checked
    before the rest is read (Codex). Anything wrong is a ValueError."""
    with open(path, "rb") as f:
        b = f.read(33)
        if b[:8] != b"\x89PNG\r\n\x1a\n" or len(b) < 33 or b[12:16] != b"IHDR":
            raise ValueError("%s is not a PNG" % path)
        w, h = struct.unpack_from(">II", b, 16)
        if not (0 < w <= max_side and 0 < h <= max_side):
            raise ValueError("%s is %dx%d: %d at most" % (path, w, h, max_side))
        cap = h * (w * 4 + 1) * 102 // 100 + (1 << 20)   # even stored (uncompressed) blocks fit in this
        if os.path.getsize(path) > cap:
            raise ValueError("%s is larger than a %dx%d picture can be" % (path, w, h))
        return b + f.read(cap)


def read_png(path, max_side=MAX_OUT):
    return decode_png(load_png(path, max_side), path)


def decode_png(b, path):
    """(width, height, RGBA bytes) of load_png's 8-bit RGB or RGBA picture. Anything wrong with it is a ValueError;
    path is only for the message."""
    i, idat, head, ended = 8, [], None, False
    while i + 12 <= len(b):
        n = struct.unpack_from(">I", b, i)[0]
        if i + 12 + n > len(b):
            raise ValueError("%s: a chunk runs past the end of the file" % path)
        t, d = b[i + 4:i + 8], b[i + 8:i + 8 + n]
        if zlib.crc32(d, zlib.crc32(t)) != struct.unpack_from(">I", b, i + 8 + n)[0]:
            raise ValueError("%s: a chunk is damaged" % path)
        i += 12 + n
        if t == b"IHDR":
            if n != 13 or i != 33:   # i is past this chunk: the first one only, whose sides load_png checked
                raise ValueError("%s: its header is damaged" % path)
            head = struct.unpack_from(">IIBBBBB", d)
        elif t == b"IDAT":
            idat.append(d)
        elif t == b"IEND":
            ended = True
            break
    if not head:
        raise ValueError("%s has no header" % path)
    if not ended:   # the file was cut off, if only after its last row (Codex)
        raise ValueError("%s: its end is missing" % path)
    w, h, depth, ct, _, _, lace = head
    if depth != 8 or ct not in (2, 6) or lace:
        raise ValueError("%s: only plain 8-bit RGB and RGBA PNG files are read" % path)
    bpp = 4 if ct == 6 else 3
    stride = w * bpp
    need = h * (stride + 1)
    try:
        z = zlib.decompressobj()
        raw = z.decompress(b"".join(idat), need + 1)   # never more than the picture can hold
    except zlib.error as e:
        raise ValueError("%s: %s" % (path, e))
    if len(raw) != need or not z.eof:   # all the rows, and a complete stream (Codex)
        raise ValueError("%s: %d bytes of pixels%s, not %d" % (path, len(raw), "" if z.eof else " (cut off)", need))
    prev, out, k = bytearray(stride), bytearray(), 0
    for _y in range(h):
        kind, line = raw[k], bytearray(raw[k + 1:k + 1 + stride])
        k += 1 + stride
        if kind > 4:
            raise ValueError("%s: unknown row filter %d" % (path, kind))
        if kind == 1:
            for x in range(bpp, stride):
                line[x] = (line[x] + line[x - bpp]) & 255
        elif kind == 2:
            line = bytearray((a + c) & 255 for a, c in zip(line, prev))
        elif kind == 3:
            for x in range(stride):
                line[x] = (line[x] + (((line[x - bpp] if x >= bpp else 0) + prev[x]) >> 1)) & 255
        elif kind == 4:
            for x in range(stride):
                a = line[x - bpp] if x >= bpp else 0
                u = prev[x]
                c = prev[x - bpp] if x >= bpp else 0
                pa, pb, pc = abs(u - c), abs(a - c), abs(a + u - 2 * c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else u if pb <= pc else c)) & 255
        prev = line
        out += line
    if bpp == 3:
        rgba = bytearray(w * h * 4)
        for c in range(3):
            rgba[c::4] = out[c::3]
        rgba[3::4] = b"\xff" * (w * h)
        return w, h, bytes(rgba)
    return w, h, bytes(out)


def write_png(path, w, h, rgba):
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    raw = b"".join(b"\0" + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))
    with open(path + ".new", "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
    os.replace(path + ".new", path)


def bleed(w, h, rgba):
    """Colour into pixels of alpha 0 from their visible neighbours, BLEED pixels deep."""
    if 0 not in rgba[3::4]:
        return rgba
    px = bytearray(rgba)
    known = bytearray(1 if a else 0 for a in rgba[3::4])
    for _ in range(BLEED):
        found = []
        for i in range(w * h):
            if known[i]:
                continue
            x, y = i % w, i // w
            near = [j for j, ok in ((i - 1, x > 0), (i + 1, x < w - 1), (i - w, y > 0), (i + w, y < h - 1))
                    if ok and known[j]]
            if near:
                found.append((i, [sum(px[j * 4 + c] for j in near) // len(near) for c in range(3)]))
        if not found:
            break
        for i, col in found:
            px[i * 4:i * 4 + 3] = bytes(col)
            known[i] = 1
    return bytes(px)


def tiles(w, h, rgba):
    """(across, down): does the picture repeat in that direction? Its two opposite edges must be about as alike as
    neighbouring pixels are. A road with a verge on one side repeats down it but not across."""
    def diff(a, b):
        return sum(abs(x - y) for x, y in zip(a, b)) / max(1, len(a))
    rows = [rgba[y * w * 4:(y + 1) * w * 4] for y in range(h)]
    cols = [b"".join(r[x * 4:x * 4 + 4] for r in rows) for x in range(w)]

    def repeats(lines):
        if len(lines) < 4:
            return True
        near = sum(diff(lines[i], lines[i + 1]) for i in range(len(lines) - 1)) / (len(lines) - 1)
        return diff(lines[-1], lines[0]) <= 1.5 * near + 2
    return repeats(cols), repeats(rows)


def pad_edges(w, h, rgba, p, wrap):
    """The picture with a border of p pixels: from the opposite side where it repeats, else the edge repeated."""
    rows = [rgba[y * w * 4:(y + 1) * w * 4] for y in range(h)]
    q, r = min(p, w), min(p, h)
    if wrap[0]:
        wide = [(x[-q * 4:] + x + x[:q * 4]) for x in rows]
    else:
        wide = [(x[:4] * q + x + x[-4:] * q) for x in rows]
    wide = (wide[-r:] + wide + wide[:r]) if wrap[1] else (wide[:1] * r + wide + wide[-1:] * r)
    return w + 2 * q, h + 2 * r, b"".join(wide), q, r


def crop(w, rgba, x0, y0, cw, ch):
    return b"".join(rgba[((y0 + y) * w + x0) * 4:((y0 + y) * w + x0 + cw) * 4] for y in range(ch))


def _weights(n, k, linear=False, wrap=True):
    """For each of n*k output positions: 4 source indices (wrapped or held at the edge) and bicubic (Catmull-Rom) weights,
    or linear ones (never above or below the two sources: alpha)."""
    out = []
    for o in range(n * k):
        s = (o + 0.5) / k - 0.5
        i = int(s // 1)
        t = s - i
        w = (((-0.5 * t + 1.0) * t - 0.5) * t, (1.5 * t - 2.5) * t * t + 1.0,
             ((-1.5 * t + 2.0) * t + 0.5) * t, (0.5 * t - 0.5) * t * t)
        if linear:
            w = (0.0, 1.0 - t, t, 0.0)
        at = [j % n if wrap else min(n - 1, max(0, j)) for j in (i - 1, i, i + 1, i + 2)]
        out.append((at[0], at[1], at[2], at[3], w[0], w[1], w[2], w[3]))
    return out


def enlarge(w, h, plane, k, linear=False, wrap=(True, True)):
    """One channel (bytes, w*h) enlarged k times."""
    if len(set(plane)) == 1:
        return bytes([plane[0]]) * (w * k * h * k)
    wx, wy = _weights(w, k, linear, wrap[0]), _weights(h, k, linear, wrap[1])
    mid = []
    for y in range(h):
        r = plane[y * w:(y + 1) * w]
        mid.append([r[a] * p + r[b] * q + r[c] * s + r[d] * t for a, b, c, d, p, q, s, t in wx])
    out = bytearray()
    for a, b, c, d, p, q, s, t in wy:
        out += bytes(min(255, max(0, int(u * p + v * q + x * s + z * t + 0.5)))
                     for u, v, x, z in zip(mid[a], mid[b], mid[c], mid[d]))
    return bytes(out)


def plain(w, h, rgba, k):
    """Colour by bicubic, from the picture with colour carried into its clear pixels; alpha linear."""
    colour = bleed(w, h, rgba)
    wrap = tiles(w, h, colour)
    out = bytearray(w * k * h * k * 4)
    for c in range(3):
        out[c::4] = enlarge(w, h, colour[c::4], k, wrap=wrap)
    out[3::4] = enlarge(w, h, rgba[3::4], k, linear=True, wrap=wrap)
    return bytes(out)


def detail(w, h, plane, wrap=(True, True)):
    """A channel's fine grain: each pixel against the mean of its 3 x 3 neighbourhood, around 128."""
    across = []
    for y in range(h):
        r = plane[y * w:(y + 1) * w]
        left, right = (r[-1:], r[:1]) if wrap[0] else (r[:1], r[-1:])
        across.append([a + b + c for a, b, c in zip(left + r[:-1], r, r[1:] + right)])
    out = bytearray()
    for y in range(h):
        out += bytes(min(255, max(0, 128 + plane[y * w + x] - (a + b + c + 4) // 9))
                     for x, (a, b, c) in enumerate(zip(across[(y - 1) % h if wrap[1] else max(0, y - 1)], across[y],
                                                       across[(y + 1) % h if wrap[1] else min(h - 1, y + 1)])))
    return bytes(out)


def add_grain(w, h, big, rgba, k, strength, wrap=(True, True)):
    """Upscaling models read fine grain (gravel, rock) as noise and remove it: put the original's back."""
    if strength <= 0:
        return
    add = [int((v - 128) * strength) for v in range(256)]
    for c in range(3):
        d = enlarge(w, h, detail(w, h, rgba[c::4], wrap), k, wrap=wrap)
        big[c::4] = bytes(min(255, max(0, v + add[g])) for v, g in zip(big[c::4], d))


def match(w, h, big, rgba, k, wrap=(True, True)):
    """Models shift colours (a little darker and bluer): each area gets the original's average back."""
    W = w * k
    for c in range(3):
        plane, orig, off = bytes(big[c::4]), rgba[c::4], bytearray()
        for y in range(h):
            col = list(map(sum, zip(*(plane[o:o + W] for o in range(y * k * W, (y + 1) * k * W, W)))))
            off += bytes(min(255, max(0, 128 + v - round(sum(col[x * k:x * k + k]) / (k * k))))
                         for x, v in enumerate(orig[y * w:(y + 1) * w]))
        off = bytes(off)
        mean = bytes(min(255, max(0, v - d + 128)) for v, d in zip(off, detail(w, h, off, wrap)))   # 3 x 3 pixels
        big[c::4] = bytes(min(255, max(0, v + d - 128)) for v, d in zip(plane, enlarge(w, h, mean, k, linear=True, wrap=wrap)))


def limit(w, h, big, rgba, k, margin, wrap=(True, True)):
    """Models overdraw thin lines (grey ones come out white). Each colour of big stays within margin of what the
    original has in the 3 x 3 pixels around it."""
    down = tuple(max(0, v - margin) for v in range(256))
    up = tuple(min(255, v + margin) for v in range(256))
    for c in range(3):
        plane, lows, highs = rgba[c::4], [], []
        for y in range(h):
            r = plane[y * w:(y + 1) * w]
            left, right = (r[-1:], r[:1]) if wrap[0] else (r[:1], r[-1:])
            near = (left + r[:-1], r, r[1:] + right)
            lows.append(bytes(map(min, *near)))
            highs.append(bytes(map(max, *near)))
        out = bytearray(big[c::4])
        for y in range(h):
            a, b = ((y - 1) % h, (y + 1) % h) if wrap[1] else (max(0, y - 1), min(h - 1, y + 1))
            lo = bytes(v for l in map(min, lows[a], lows[y], lows[b]) for v in (down[l],) * k)
            hi = bytes(v for l in map(max, highs[a], highs[y], highs[b]) for v in (up[l],) * k)
            for o in range(y * k * w * k, (y + 1) * k * w * k, w * k):
                out[o:o + w * k] = bytes(map(min, map(max, out[o:o + w * k], lo), hi))
        big[c::4] = out


def bounded_map(ex, fn, jobs, limit):
    """ex.map in order, with at most limit jobs submitted at a time (not the whole list at once: Codex)."""
    pending = collections.deque()
    for j in jobs:
        pending.append(ex.submit(fn, j))
        if len(pending) >= limit:
            yield pending.popleft().result()
    while pending:
        yield pending.popleft().result()


# the per-picture work, each in a worker process (module-level, so Windows can start them)
def _do_plain(job):
    src, dst = job
    try:
        w, h, px = read_png(src, MAX_SRC)
        write_png(dst, w * K, h * K, plain(w, h, px, K))
    except (OSError, ValueError, MemoryError) as e:
        return str(e) or type(e).__name__


def _do_before(job):
    """The dumped picture, made ready for the upscaler; returns the few numbers needed afterwards (the pixels are
    read again then, so the main process holds no pictures: Codex)."""
    src, dst = job
    try:
        data = load_png(src, MAX_SRC)   # hashed and decoded from the same bytes (Codex)
        digest = hashlib.sha256(data).hexdigest()
        w, h, px = decode_png(data, src)
        colour = bleed(w, h, px)
        wrap = tiles(w, h, colour)
        pw, ph, padded, q, r = pad_edges(w, h, colour, PAD, wrap)
        opaque = bytearray(padded)
        opaque[3::4] = b"\xff" * (pw * ph)
        write_png(dst, pw, ph, bytes(opaque))
        return None, (w, h, pw, ph, q, r, wrap, digest)
    except (OSError, ValueError, MemoryError) as e:
        return str(e) or type(e).__name__, None


def _do_after(job):
    """The upscaled picture: the border cut off, the alpha put back."""
    orig, src, dst, grain, (w, h, pw, ph, q, r, wrap, digest) = job
    try:
        data = load_png(orig, MAX_SRC)
        if hashlib.sha256(data).hexdigest() != digest:   # edited while the model ran: the picture and its alpha would not match (Codex)
            raise ValueError("%s changed while the pack was made" % orig)
        ow, oh, opx = decode_png(data, orig)
        alpha, colour = opx[3::4], bleed(w, h, opx)
        W, H, px = read_png(src)
        if (W, H) != (pw * K, ph * K):
            raise ValueError("the upscaler made %dx%d, not %dx%d" % (W, H, pw * K, ph * K))
        big = bytearray(crop(W, px, q * K, r * K, w * K, h * K))
        add_grain(w, h, big, colour, K, grain, wrap)
        match(w, h, big, colour, K, wrap)
        limit(w, h, big, colour, K, MARGIN, wrap)
        big[3::4] = enlarge(w, h, alpha, K, linear=True, wrap=wrap)
        write_png(dst, w * K, h * K, bytes(big))
    except (OSError, ValueError, MemoryError) as e:
        return str(e) or type(e).__name__


def workers():
    """As many worker processes as the processor has and the free memory allows (Codex)."""
    free = 0
    try:
        import ctypes

        class MS(ctypes.Structure):
            _fields_ = [("len", ctypes.c_ulong), ("load", ctypes.c_ulong)] + [(n, ctypes.c_ulonglong) for n in (
                "phys", "avail", "pagefile", "availpage", "virt", "availvirt", "ext")]
        m = MS(); m.len = ctypes.sizeof(MS)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)):
            free = m.avail
    except (ImportError, AttributeError, OSError):
        pass
    by_memory = max(1, free // WORKER_MEMORY) if free else 4
    return max(1, min(61, os.cpu_count() or 2, by_memory))


def main(argv):
    ap = argparse.ArgumentParser(description="Make an HD texture pack from a texture dump.")
    ap.add_argument("game", help="the game's folder (it holds textures\\dump)")
    ap.add_argument("--upscaler", help="the upscaling program (realesrgan-ncnn-vulkan.exe)")
    ap.add_argument("--model", default="realesrgan-x4plus")
    ap.add_argument("--grain", type=float, default=GRAIN, help="0 = the model's picture as it is (default %(default)s)")
    ap.add_argument("--plain", action="store_true", help="plain bicubic for every picture; no upscaler")
    a = ap.parse_args(argv)
    if not 0 <= a.grain <= 3:
        print("--grain takes 0 to 3")
        return 2
    tex = os.path.join(a.game, "textures")
    dump, pack = os.path.join(tex, "dump"), os.path.join(tex, "pack")
    if not os.path.isdir(dump):
        print("no %s: set texture_dump = 1 in tenchu.ini and play first" % dump)
        return 2
    if not a.plain and not a.upscaler:
        print("give --upscaler=PROGRAM, or --plain")
        return 2
    os.makedirs(pack, exist_ok=True)
    try:
        with open(os.path.join(tex, "keep.txt"), encoding="utf-8") as f:
            keep = {s.strip().lower() for s in f if s.strip() and not s.startswith("#")}
    except FileNotFoundError:
        keep = set()
    todo = sorted(n for n in os.listdir(dump) if n.lower().endswith(".png") and not os.path.exists(os.path.join(pack, n)))
    soft = [n for n in todo if a.plain or n[:-4].lower() in keep]
    model = [n for n in todo if n not in set(soft)]
    print("%d new pictures: %d for the upscaler, %d plain" % (len(todo), len(model), len(soft)), flush=True)
    failed = 0

    def report(label, names, results):
        bad = 0
        for i, (n, e) in enumerate(zip(names, results)):
            if e:
                bad += 1
                print("%s: %s" % (n, e))
            if (i + 1) % 100 == 0:
                print("%s %d / %d" % (label, i + 1, len(names)), flush=True)
        return bad

    n_workers = workers()
    print("%d worker processes" % n_workers, flush=True)
    with concurrent.futures.ProcessPoolExecutor(max_workers=n_workers) as ex:
        failed += report("plain", soft, bounded_map(ex, _do_plain, [(os.path.join(dump, n), os.path.join(pack, n)) for n in soft], 2 * n_workers))
        if model:
            work = tempfile.mkdtemp(prefix="hdpack-")
            try:
                src, dst = os.path.join(work, "in"), os.path.join(work, "out")
                os.makedirs(src)
                os.makedirs(dst)
                info, errors = {}, []
                for n, (e, got) in zip(model, bounded_map(ex, _do_before, [(os.path.join(dump, n), os.path.join(src, n)) for n in model], 2 * n_workers)):
                    errors.append(e)
                    if got:
                        info[n] = got
                failed += report("prepared", model, errors)
                cmd = shlex.split(a.upscaler, posix=False) if not os.path.isfile(a.upscaler) else [a.upscaler]
                cmd = [c.strip('"') for c in cmd]
                print("running the upscaler over %d pictures" % len(info), flush=True)
                rc = subprocess.call(cmd + ["-i", src, "-o", dst, "-n", a.model, "-s", str(K)])
                if rc:
                    print("the upscaler ended with %d" % rc)
                    return 1
                done = list(info)
                failed += report("finished", done, bounded_map(ex, _do_after, [(os.path.join(dump, n), os.path.join(dst, n), os.path.join(pack, n), a.grain, info[n])
                                                                          for n in done], 2 * n_workers))
            finally:
                shutil.rmtree(work, ignore_errors=True)
    print("done: %d pictures in %s, %d failed" % (len([n for n in os.listdir(pack) if n.endswith(".png")]), pack, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
