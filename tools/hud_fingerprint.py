r"""Write the HUD files for sharing: every original 8x8 square is replaced by its fingerprint.

The split writes tiles.txt, patterns.txt and pictures.txt with each original square's pixel
layout ("shape", 64 bytes) - enough to rebuild the original HUD graphics. The shared pack
gets fingerprints instead:
  shape hash   FNV-1a 64 of the 64 shape bytes, xor (colour count * 0x9E3779B97F4A7C15)
  outline key  FNV-1a 64 of the 64-bit see-through mask (little-endian bytes)
  plain        1 = one colour filling the whole square
The colours stay (they pick between colour variants of the same graphic). The proxy matches
fingerprints and learns each original square from the screen the first time it sees it.

usage: python -I hud_fingerprint.py <HUD dir> <output dir>     (writes the three files)
       python -I hud_fingerprint.py --check                     (values for the log self-check)
"""
import sys, os, struct

GOLD = 0x9E3779B97F4A7C15
M64 = 0xFFFFFFFFFFFFFFFF


def fnv64(b):
    v = 1469598103934665603
    for x in b:
        v = ((v ^ x) * 1099511628211) & M64
    return v


def shape_hash(part, n):
    return fnv64(part) ^ ((n * GOLD) & M64)


def mask_of(part):
    m = 0
    for i, v in enumerate(part):
        if v:
            m |= 1 << i
    return m


def mask_key(m):
    return fnv64(struct.pack("<Q", m))


def fp(phex, n, with_mask=True, with_plain=False):
    part = bytes.fromhex(phex)
    assert len(part) == 64
    s = f"#{shape_hash(part, n):016X}"
    if with_mask:
        m = mask_of(part)
        s += f":{mask_key(m):016X}"
        if with_plain:
            s += f":{1 if n == 1 and m == M64 else 0}"
    return s


def convert(src, dst):
    os.makedirs(dst, exist_ok=True)
    n_sq = 0
    p = os.path.join(src, "tiles.txt")
    if os.path.exists(p):
        out = []
        for ln in open(p):
            t = ln.split()
            if not t:
                continue
            if t[0] == "=":                       # = <tile|-> <n> <shape> <colours>
                out.append(f"= {t[1]} {t[2]} {fp(t[3], int(t[2]), with_mask=False)} {t[4]}")
            else:                                  # <tile> <size> <n> <shape> <colours>
                out.append(f"{t[0]} {t[1]} {t[2]} {fp(t[3], int(t[2]))} {t[4]}")
            n_sq += 1
        open(os.path.join(dst, "tiles.txt"), "w", newline="\n").write("\n".join(out) + "\n")
    p = os.path.join(src, "patterns.txt")
    if os.path.exists(p):
        out = []
        for ln in open(p):
            t = ln.split()
            if not t:
                continue
            if t[0] == "pattern":
                out.append(ln.rstrip("\r\n")); continue
            c, r, sid, nc, phex, chex = t        # <c> <r> <slice|-> <ncol> <shape> <colours|->
            out.append(f"{c} {r} {sid} {nc} {fp(phex, int(nc), with_plain=True)} {chex}")
            n_sq += 1
        open(os.path.join(dst, "patterns.txt"), "w", newline="\n").write("\n".join(out) + "\n")
    p = os.path.join(src, "pictures.txt")
    if os.path.exists(p):
        out = []
        for ln in open(p):
            t = ln.split()
            if not t:
                continue
            cells = []
            for a in t[1:]:                       # c,r,<shape>[,<colours>]
                q = a.split(",")
                part = bytes.fromhex(q[2])
                cells.append(",".join([q[0], q[1], f"#{shape_hash(part, max(part)):016X}"] + q[3:]))
                n_sq += 1
            out.append(" ".join([t[0]] + cells))
        open(os.path.join(dst, "pictures.txt"), "w", newline="\n").write("\n".join(out) + "\n")
    return n_sq


def main():
    if len(sys.argv) == 2 and sys.argv[1] == "--check":
        s = bytes(i % 3 for i in range(64))
        print(f"{mask_key(M64):016X} {shape_hash(bytes(64), 0):016X} {shape_hash(s, 2):016X}")
        return
    if len(sys.argv) != 3:
        print(__doc__); sys.exit(1)
    n = convert(sys.argv[1], sys.argv[2])
    print(f"{n} original squares written as fingerprints -> {sys.argv[2]}")


if __name__ == "__main__":
    main()
