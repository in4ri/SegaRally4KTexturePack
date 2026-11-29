"""Shared helpers for the 2D tile-layer (HUD) tools.

A tile is identified by its *shape*: the 8x8 pattern of which pixels share a colour
(transparent = 0, other colours numbered 1..n in order of first appearance). The
same graphic in another colour (flashing START!, fading text) has the same shape,
so one HD painting covers every colour variant; the proxy recolours it to match.
"""
import hashlib, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pngio import read_png, write_png

CELL = 8
LW, LH = 496, 384

def cell_px(d, w, cx, cy):
    """64 RGBA pixels (bytes of 4) of the 8x8 cell at pixel (cx, cy)."""
    return [bytes(d[((cy + y) * w + cx + x) * 4:((cy + y) * w + cx + x) * 4 + 4]) for y in range(8) for x in range(8)]

def canon(px):
    """(partition bytes[64], colours list) for 64 RGBA pixels; None if fully transparent."""
    cols, part = {}, bytearray(64)
    for i, p in enumerate(px):
        if p[3]:
            part[i] = cols.setdefault(p, len(cols) + 1)
    if not cols:
        return None
    return bytes(part), list(cols)

def key_of(part):
    return hashlib.md5(part).hexdigest()[:12]

def is_flat(part):
    """One colour filling the whole cell: matches plain blocks anywhere, never used."""
    return all(v == 1 for v in part)

def render_tile(part, colours):
    """RGBA bytes (8x8) from a partition and its colours."""
    out = bytearray(256)
    for i, v in enumerate(part):
        if v:
            out[i * 4:i * 4 + 4] = colours[v - 1]
    return bytes(out)

def render_layout(layout, tiles, scale):
    """layout: rows of tile keys (or None); tiles: key -> 8x8 RGBA bytes."""
    rows, cols = len(layout), len(layout[0])
    W, H = cols * CELL * scale, rows * CELL * scale
    px = bytearray(W * H * 4)
    for r, line in enumerate(layout):
        for c, k in enumerate(line):
            if not k:
                continue
            blk = tiles[k]
            for y in range(CELL * scale):
                src = (y // scale) * CELL
                o = ((r * CELL * scale + y) * W + c * CELL * scale) * 4
                for x in range(CELL * scale):
                    i = (src + x // scale) * 4
                    px[o + x * 4:o + x * 4 + 4] = blk[i:i + 4]
    return W, H, bytes(px)

def grid_cells(d, w, h, ox, oy):
    """{(col,row): (key, part, colours)} for non-empty cells on the grid at (ox,oy)."""
    out = {}
    for row, cy in enumerate(range(oy, h - CELL + 1, CELL)):
        for col, cx in enumerate(range(ox, w - CELL + 1, CELL)):
            c = canon(cell_px(d, w, cx, cy))
            if c:
                out[(col, row)] = (key_of(c[0]), c[0], c[1])
    return out
