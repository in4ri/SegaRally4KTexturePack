r"""Fingerprints for the 3D texture pack, so the proxy can recognise each original texture
without the original dumps (TextureRips) having to be shipped.

For every srallyc.pat line, the original dump TextureRips\ID1_ID2.png is turned into the
texels the game holds (4-bit value = grey >> 4; pixels the old emulator marked see-through,
alpha 0, are texel 15) and hashed: FNV-1a 64 over the w*h texels, one byte each - the same
hash the proxy computes over the game's texture sheet. Checked against 546 textures dumped
from the native port: identical texels in every case.

Output lines (hex): "ID1 ID2 W H OPAQUE HASH"   (OPAQUE = texels that are not 15)

usage: python -I make_fingerprints.py <pat file> <TextureRips dir> <output .fp>
"""
import sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pngio import read_png


def texels_of_rip(path):
    w, h, bpp, d = read_png(path)
    out = bytearray(w * h)
    for i in range(w * h):
        v = d[i * bpp] >> 4
        if bpp == 4 and d[i * bpp + 3] == 0:
            v = 15
        out[i] = v
    return w, h, bytes(out)


def fnv64(b):
    v = 1469598103934665603
    for x in b:
        v = ((v ^ x) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return v


def main():
    if len(sys.argv) != 4:
        print(__doc__); sys.exit(1)
    pat, rips, out = sys.argv[1:4]
    seen, lines, missing = set(), [], []
    for ln in open(pat, encoding="latin-1"):
        p = ln.strip().split()
        if len(p) < 4 or p[0].startswith("//"):
            continue
        try:
            id1, id2 = int(p[0], 16), int(p[1], 16)
        except ValueError:
            continue
        if (id1, id2) in seen:
            continue
        seen.add((id1, id2))
        f = os.path.join(rips, f"{id1:X}_{id2:X}.png")
        if not os.path.exists(f):
            missing.append(f"{id1:X}_{id2:X}"); continue
        w, h, t = texels_of_rip(f)
        lines.append(f"{id1:X} {id2:X} {w:X} {h:X} {sum(1 for v in t if v != 15):X} {fnv64(t):016X}")
    with open(out, "w", newline="\n") as fh:
        fh.write("\n".join(lines) + "\n")
    print(f"{len(lines)} fingerprints -> {out}")
    if missing:
        print(f"no original dump for {len(missing)}: {', '.join(missing)}")


if __name__ == "__main__":
    main()
