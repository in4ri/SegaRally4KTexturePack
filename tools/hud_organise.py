r"""Build the organised HUD editing set (version 4) from the proxy's layer captures.

Pictures to edit go in <HUD>\elements (4x in-game size); untouched copies in elements_original.
  E###   instruments you edited earlier (speedometer dial) - kept as they are
  F01    the plain 8x8 font from the program ROM (96 characters)
  F02    the big chrome menu-countdown digits, each once
  F03..  fonts found in the captures: every character of one style once (race times,
         speed, position, countdown, score tables, initials ...). The game builds every
         number and name from these; the proxy recognises each character wherever it is
         on screen and draws it from your painting.
  G##    the gear box in each state
  S###   fixed graphics (labels, signs, banners, logos, menu buttons ...), each once
  B##    whole background pictures (title, stage intros, menu backdrops); graphics shown
         on top of a backdrop (menu buttons, plates) are S elements of their own

How text is told apart from fixed graphics: captures of the same screen are grouped; cells
that change between them are text. Text lines are cut into 1-cell-wide slices, and a slice
always followed by the same slice (and that one always preceded by it) belongs to the same
character. A character seen only at the same spot as a fuller one, a few frames apart, is a
fade / dissolve frame of it and is left out.

Paintings in earlier elements are carried over: wherever a new element shows the same
tiles in the same arrangement as an element you painted, your painting is copied in.
Earlier pictures that no longer exist are moved to <HUD>\old_edits. A picture you put in
elements\ yourself (e.g. copied back from old_edits) counts as a painting of the graphic with the
same capture name; a painted picture is never deleted - at worst it is moved to old_edits.

Also written: layout.json (version 4), occurrences.json (every tile seen and where, for the
plain-font colour rules) and known.bin (every tile seen, for the proxy's scroll detection).

usage: python -I hud_organise.py <texdump\layers> <HUD dir> <srallyc.zip> [cache.pkl]
"""
import sys, os, glob, json, hashlib, shutil, zipfile, collections, random, pickle, struct
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hudlib import *

SCALE = 4
SPEEDO_REGION = {(x, y) for x in range(8, 112, 8) for y in range(264, 368, 8)}   # dial + gear box


def vkey(part, cols):
    """Tile identity: shape + exact colours."""
    return hashlib.md5(part + b"".join(cols)).hexdigest()[:16]


def load_caps(layers, which):
    caps, seen = [], set()
    for f in sorted(glob.glob(os.path.join(layers, f"*{which}*.png"))):
        w, h, bpp, d = read_png(f)
        if bpp != 4 or (w, h) != (LW, LH):
            continue
        k = hashlib.md5(d).digest()
        if k in seen or not any(d[i] for i in range(3, len(d), 4)):
            continue
        seen.add(k)
        caps.append(dict(name=os.path.basename(f)[:-4], d=d))
    return caps


def offset_anchors(hud, old):
    """Pixel blocks of your painted graphics that sit off the 0,0 grid (FINISH!! at x59 y151):
    wherever one is found in a capture, that capture is aligned to its grid."""
    out = []
    for e in old.get("elements", []):
        x, y = e.get("x"), e.get("y")
        if x is None or y is None or (x % 8 == 0 and y % 8 == 0):
            continue
        p, po = (os.path.join(hud, s, e["name"] + ".png") for s in ("elements", "elements_original"))
        if not (os.path.exists(p) and os.path.exists(po)) or open(p, "rb").read() == open(po, "rb").read():
            continue
        cells = cells_from_png(po)
        for (c, r), (k, part, cols) in sorted(cells.items(), key=lambda t: (-len(t[1][2]), t[0]))[:3]:
            blk = render_tile(part, cols)
            ry = max(range(8), key=lambda yy: len({blk[yy * 32 + q * 4:yy * 32 + q * 4 + 4] for q in range(8)}))
            out.append((blk, ry, (x % 8, y % 8)))
    return out


def anchor_offset(d, anchors):
    """Grid offset where painted off-grid blocks occur in this capture (two must agree)."""
    votes = collections.Counter()
    d = bytes(d)
    for blk, ry, _ in anchors:
        row = blk[ry * 32:ry * 32 + 32]
        if not any(row[3::4]):
            continue
        pos = d.find(row)
        n = 0
        while pos != -1 and n < 64:
            n += 1
            if pos % 4 == 0:
                pix = pos // 4
                py, px = divmod(pix, LW)
                y0 = py - ry
                if px + 8 <= LW and 0 <= y0 and y0 + 8 <= LH and all(
                        d[((y0 + yy) * LW + px) * 4:((y0 + yy) * LW + px) * 4 + 32] == blk[yy * 32:yy * 32 + 32] for yy in range(8)):
                    votes[(px % 8, y0 % 8)] += 1
            pos = d.find(row, pos + 1)
    if votes:
        off, n = votes.most_common(1)[0]
        if n >= 2 and off != (0, 0):
            return off
    return None


def choose_offsets(caps, anchors=()):
    """Grid offset per capture. Most screens sit on (0,0); scrolled ones are moved to the
    offset whose tile shapes best agree with the other captures."""
    freq = collections.Counter()
    for c in caps:
        c["g00"] = grid_cells(c["d"], LW, LH, 0, 0)
        for k in {v[0] for v in c["g00"].values()}:
            freq[k] += 1
    rnd = random.Random(1)
    for c in caps:
        g = c["g00"]
        best = (0, 0, 0)
        found = anchor_offset(c["d"], anchors)
        if found and g and sum(1 for v in g.values() if freq[v[0]] >= 3) / len(g) >= 0.6:
            found = None      # this screen already fits the normal grid (its squares are seen on many
                              # screens): the painted graphic was cut from a shifted screen, and the same
                              # pixels merely line up here (the SEGA logo on every attract/score screen)
        if found:                                     # a painted graphic seen off the 0,0 grid
            c["off"] = found
            del c["g00"]
            gg = grid_cells(c["d"], LW, LH, *found)
            c["cells"] = {pos: (vkey(part, cols), part, cols) for pos, (_, part, cols) in gg.items()}
            continue
        if g:
            s00 = sum(1 for v in g.values() if freq[v[0]] >= 2) / len(g)
            best = (s00 + 0.02, 0, 0)
            if s00 < 0.6:
                pos = [(cx, cy) for cy in range(0, LH - 16, 8) for cx in range(0, LW - 16, 8)]
                sample = rnd.sample(pos, min(220, len(pos)))
                for oy in range(8):
                    for ox in range(8):
                        if (ox, oy) == (0, 0):
                            continue
                        n = hit = 0
                        for cx, cy in sample:
                            cc = canon(cell_px(c["d"], LW, cx + ox, cy + oy))
                            if cc:
                                n += 1
                                hit += freq[key_of(cc[0])] >= 2
                        if n and hit / n > best[0]:
                            best = (hit / n, ox, oy)
        c["off"] = (best[1], best[2])
        g = g if c["off"] == (0, 0) else grid_cells(c["d"], LW, LH, *c["off"])
        del c["g00"]
        c["cells"] = {pos: (vkey(part, cols), part, cols) for pos, (_, part, cols) in g.items()}


def bridged_components(cells):
    """Graphics: 8-connected cells, bridging one empty cell within a row (word gaps)."""
    left, groups = set(cells), []
    while left:
        seed = left.pop(); grp, todo = {seed}, [seed]
        while todo:
            c, r = todo.pop()
            for dc in (-2, -1, 0, 1, 2):
                for dr in (-1, 0, 1):
                    if abs(dc) == 2 and dr:
                        continue
                    n = (c + dc, r + dr)
                    if n in left:
                        left.remove(n); grp.add(n); todo.append(n)
        groups.append(grp)
    return groups


def rom_font(zf):
    z = zipfile.ZipFile(zf)
    A, B = z.read("epr-17888c.12"), z.read("epr-17889c.13")
    P = b"".join(A[i:i + 2] + B[i:i + 2] for i in range(0, len(A), 2))
    base = 0x264C0 - (ord("N") - 0x20) * 8          # glyph table, ASCII 0x20..0x7F
    glyphs = []
    for ch in range(96):
        g = P[base + ch * 8:base + ch * 8 + 8]
        part = bytes(1 if (g[i // 8] >> (7 - i % 8)) & 1 else 0 for i in range(64))
        glyphs.append(part if any(part) else None)
    return glyphs


def cells_from_png(path):
    """Cells of an exported 4x element picture: pos -> (vkey, part, colours)."""
    W, H, bpp, d = read_png(path)
    out = {}
    for r in range(H // (CELL * SCALE)):
        for c in range(W // (CELL * SCALE)):
            px = []
            for y in range(CELL):
                for x in range(CELL):
                    o = (((r * CELL + y) * SCALE) * W + (c * CELL + x) * SCALE) * bpp
                    px.append(bytes(d[o:o + 4]) if bpp == 4 else bytes(d[o:o + 3]) + b"\xff")
            cc = canon(px)
            if cc:
                out[(c, r)] = (vkey(*cc), cc[0], cc[1])
    return out


def opaque_rows(part, r):
    return [r * 8 + yy for yy in range(8) if any(part[yy * 8:yy * 8 + 8])]


def line_cells(T, comp, cells):
    """Text lines of a component: each horizontally separate cluster of text cells is split
    into pixel-row runs; cells of the component in the cluster's columns go to the run that
    holds most of their pixels."""
    res, taken = [], set()
    for tg in bridged_components(T):
        rows = sorted({y for p in tg for y in opaque_rows(cells[p][1], p[1])})
        pr = []
        s0 = p0 = rows[0]
        for y in rows[1:]:
            if y != p0 + 1:
                pr.append((s0, p0)); s0 = y
            p0 = y
        pr.append((s0, p0))
        x0, x1 = min(x for x, _ in tg) - 1, max(x for x, _ in tg) + 1
        out = [set() for _ in pr]
        for p in comp:
            if p in taken or not (x0 <= p[0] <= x1):
                continue
            ys = opaque_rows(cells[p][1], p[1])
            best = max(range(len(pr)), key=lambda i: sum(pr[i][0] <= y <= pr[i][1] for y in ys))
            if any(pr[best][0] <= y <= pr[best][1] for y in ys):
                out[best].add(p)
        for grp in out:
            if grp:
                taken |= grp
                res.append((min(r for _, r in grp), max(r for _, r in grp), grp))
    return res


def mask_sub(big, small):
    """Every opaque pixel of `small` is opaque in `big` (both: dicts rel pos -> partition)."""
    for p, ps in small.items():
        pb = big.get(p)
        if pb is None or any(b and not a for a, b in zip(pb, ps)):
            return False
    return True


def mask_sub_at(big, small, dx, dy):
    """`small` shifted by (dx, dy) cells lies inside `big`'s pixels."""
    return mask_sub(big, {(x + dx, y + dy): p for (x, y), p in small.items()})


def merged_of(fine, coarse):
    """`coarse` is `fine` with some colour regions merged (what a fade does)."""
    m = {}
    for a, b in zip(fine, coarse):
        if (a == 0) != (b == 0):
            return False
        if a and m.setdefault(a, b) != b:
            return False
    return True


def npix(cells):
    return sum(1 for part in cells.values() for v in part if v)


# =================================================================================================
def analyse(front, text_override=None):
    """Text vs fixed graphics. Returns (glyph instances, lines, static pieces).
    text_override: capture idx -> abs positions that are text (else: cells that change)."""
    A = []
    for c in front:
        ox, oy = c["off"]
        A.append({(ox + x * 8, oy + y * 8): v for (x, y), v in c["cells"].items()})
    S = [{(p, v[1]) for p, v in a.items()} for a in A]
    par = list(range(len(front)))
    def f(i):
        while par[i] != i:
            par[i] = par[par[i]]; i = par[i]
        return i
    for i in range(len(S)):
        for j in range(i + 1, len(S)):
            if len(S[i] & S[j]) >= 0.5 * min(len(S[i]), len(S[j])):
                par[f(i)] = f(j)
    groups = collections.defaultdict(list)
    for i in range(len(front)):
        groups[f(i)].append(i)
    text_pos = {}
    for g in groups.values():
        seen = collections.defaultdict(set)
        for i in g:
            for p, v in A[i].items():
                seen[p].add(v[1])
        tp = {p for p, s in seen.items() if len(s) >= 2}
        for i in g:
            text_pos[i] = tp if len(g) > 1 else set()

    runs, static = [], []
    for ci, c in enumerate(front):
        ox, oy = c["off"]; cells = c["cells"]
        race = is_race(c)
        c["race"] = race
        tp = (text_override.get(ci, set()) if text_override is not None else text_pos[ci]) - (SPEEDO_REGION if race else set())
        for comp in bridged_components(set(cells)):
            if race:
                comp = {p for p in comp if (ox + p[0] * 8, oy + p[1] * 8) not in SPEEDO_REGION}
                if not comp:
                    continue
            T = {p for p in comp if (ox + p[0] * 8, oy + p[1] * 8) in tp}
            if not T:
                static.append((ci, comp)); continue
            used = set()
            for r0, r1, grp in line_cells(T, comp, cells):
                used |= grp
                xs = sorted({x for x, r in grp})
                cur = None
                for x in range(xs[0], xs[-1] + 2):
                    unit = tuple(cells[(x, r)][1] if (x, r) in grp else None for r in range(r0, r1 + 1))
                    if all(u is None for u in unit):
                        if cur:
                            runs.append(cur); cur = None
                        continue
                    if cur is None:
                        cur = (ci, r0, [], [])
                    cur[2].append(x); cur[3].append(unit)
                if cur:
                    runs.append(cur)
            rest = comp - used
            for sub in (bridged_components(rest) if rest else []):
                static.append((ci, sub))

    # slices always followed / preceded by the same slice belong to one character
    R = collections.defaultdict(set); L = collections.defaultdict(set)
    for ci, r0, xs, us in runs:
        for i, u in enumerate(us):
            R[u].add(us[i + 1] if i + 1 < len(us) else "END")
            L[u].add(us[i - 1] if i else "START")
    inst = collections.defaultdict(list)     # glyph key -> [(ci, cell set)]
    lines = collections.defaultdict(list)    # (ci, r0) -> [(x0, x1, key)]
    for ci, r0, xs, us in runs:
        cuts = [0] + [i for i in range(1, len(us)) if not (R[us[i - 1]] == {us[i]} and L[us[i]] == {us[i - 1]})] + [len(us)]
        # a slice shared by several characters (left half of 0 / 6 / 8) joins the next piece
        # when one side always pairs with the other, up to the usual character width
        wmax = 2 if len(us[0]) <= 3 else 3
        merged = [0]
        for i in range(1, len(cuts) - 1):
            c = cuts[i]
            if (R[us[c - 1]] == {us[c]} or L[us[c]] == {us[c - 1]}) and cuts[i + 1] - merged[-1] <= wmax:
                continue
            merged.append(c)
        cuts = merged + [len(us)]
        for a, b in zip(cuts, cuts[1:]):
            cs = {(xs[i], r0 + r) for i in range(a, b) for r in range(len(us[i])) if us[i][r] is not None}
            ymin = min(r for _, r in cs)
            key = tuple(sorted((x - xs[a], y - ymin, front[ci]["cells"][(x, y)][0]) for x, y in cs))
            inst[key].append((ci, cs))
            lines[(ci, r0)].append((xs[a], xs[b - 1], key))
    return inst, lines, static


def capture_groups(front):
    """Captures of the same screen: they share >= 50% of their (position, shape) cells."""
    S = []
    for c in front:
        ox, oy = c["off"]
        S.append({((ox + x * 8, oy + y * 8), v[1]) for (x, y), v in c["cells"].items()})
    par = list(range(len(front)))
    def f(i):
        while par[i] != i:
            par[i] = par[par[i]]; i = par[i]
        return i
    for i in range(len(S)):
        for j in range(i + 1, len(S)):
            if len(S[i] & S[j]) >= 0.5 * min(len(S[i]), len(S[j])):
                par[f(i)] = f(j)
    groups = collections.defaultdict(list)
    for i in range(len(front)):
        groups[f(i)].append(i)
    return list(groups.values())


RACE_DIAL = {}      # (abs position) -> shape of the speedometer dial (filled in by main)


def is_race(c):
    """The race HUD is on screen: most of the speedometer dial's squares are there."""
    ox, oy = c["off"]
    if not RACE_DIAL:
        return sum(1 for (x, y) in c["cells"] if (ox + x * 8, oy + y * 8) in SPEEDO_REGION) >= 40
    have = {(ox + x * 8, oy + y * 8): v[1] for (x, y), v in c["cells"].items() if (ox + x * 8, oy + y * 8) in SPEEDO_REGION}
    return sum(1 for pp, part in RACE_DIAL.items() if have.get(pp) == part) >= 0.5 * len(RACE_DIAL)


def change_slots(cis, front, reg):
    """One readout line at a fixed spot: neighbouring columns that change at the same moments
    (over the capture sequence) are one character box; a column that never changes is a gap."""
    cols = sorted({c for c, _ in reg}); rows = sorted({r for _, r in reg})
    seq = [{c: tuple(front[ci]["cells"][(c, r)][1] if (c, r) in front[ci]["cells"] else None for r in rows)
            for c in cols} for ci in cis]
    chg = {c: [a[c] != b[c] for a, b in zip(seq, seq[1:])] for c in cols}
    slots = []
    for c in cols:
        if not any(chg[c]):
            slots.append([]); continue
        if slots and slots[-1] and slots[-1][-1] == c - 1:
            ev = [(a, b) for a, b in zip(chg[c - 1], chg[c]) if a or b]
            if ev and sum(a == b for a, b in ev) >= 0.9 * len(ev):
                slots[-1].append(c); continue
        slots.append([c])
    return [sl for sl in slots if sl], rows


def dependency_slots(samples, cols):
    """Lines of a list (score tables): neighbouring columns are one character box when one
    column's content always comes with the same content in the other and they are filled
    together (a character is at most 3 cells wide)."""
    def det(a, b):
        m, n = {}, 0
        for sm in samples:
            ca = sm.get(a)
            if ca is None:
                continue
            cb = sm.get(b)
            if m.setdefault(ca, cb) != cb:
                return False
            n += 1
        return n >= 2
    slots = []
    for c in cols:
        if not any(sm.get(c) is not None for sm in samples):
            slots.append([]); continue
        if slots and slots[-1] and slots[-1][-1] == c - 1 and len(slots[-1]) < 3:
            a = c - 1
            both = sum(1 for sm in samples if sm.get(a) is not None and sm.get(c) is not None)
            either = sum(1 for sm in samples if sm.get(a) is not None or sm.get(c) is not None)
            if both >= 0.8 * either and (det(a, c) or det(c, a)):
                slots[-1].append(c); continue
        slots.append([c])
    return [sl for sl in slots if sl]


def slot_glyphs(front):
    """Characters of every changing readout: key (rel x, rel y, tile) -> [(capture, cells)],
    and key -> ids of the readouts it was seen in."""
    inst = collections.defaultdict(list)
    where = collections.defaultdict(set)
    rid = 0
    def add(ci, sl0, cs, rid):
        ymin = min(r for _, r in cs)
        key = tuple(sorted((x - sl0, y - ymin, front[ci]["cells"][(x, y)][0]) for x, y in cs))
        inst[key].append((ci, cs)); where[key].add(rid)
    for g in capture_groups(front):
        by_off = collections.defaultdict(list)
        for ci in g:
            by_off[front[ci]["off"]].append(ci)
        for (ox, oy), cis in by_off.items():
            if len(cis) < 3:
                continue
            race = sum(1 for ci in cis if is_race(front[ci])) * 2 > len(cis)
            seen = collections.defaultdict(set); present = collections.Counter()
            for ci in cis:
                for pp, v in front[ci]["cells"].items():
                    seen[pp].add(v[1]); present[pp] += 1
            D = {pp for pp, st in seen.items() if len(st) >= 2 or present[pp] < len(cis)}
            if race:
                D = {(x, y) for x, y in D if (ox + x * 8, oy + y * 8) not in SPEEDO_REGION}
            for reg in bridged_components(D):
                rid += 1
                if len({r for _, r in reg}) <= 5:                 # one line at a fixed spot
                    slots, rows = change_slots(cis, front, reg)
                    for sl in slots:
                        for ci in cis:
                            cs = {(c, r) for c in sl for r in rows if (c, r) in front[ci]["cells"]}
                            if cs:
                                add(ci, sl[0], cs, rid)
                else:                                             # a list: one sample per line
                    samples = []
                    for ci in cis:
                        cells = front[ci]["cells"]
                        pres = {pp for pp in reg if pp in cells}
                        if not pres:
                            continue
                        for r0, r1, grp in line_cells(pres, pres, cells):
                            m = {}
                            for c, r in grp:
                                m.setdefault(c, [None] * (r1 - r0 + 1))[r - r0] = cells[(c, r)][1]
                            samples.append((ci, grp, {c: tuple(v) for c, v in m.items()}))
                    slots = dependency_slots([sm[2] for sm in samples], sorted({c for c, _ in reg}))
                    for sl in slots:
                        for ci, grp, _ in samples:
                            cs = {(c, r) for c, r in grp if c in sl}
                            if cs:
                                add(ci, sl[0], cs, rid)
    return inst, where


# Readouts that show a font, measured from the captures (pixels). Each character sits in a fixed
# box (x, width in cells); a readout's characters are every distinct content of its boxes.
#   font, screen (a capture of it), rows y0..y1 (or "list" + y0..y1: lines found by pixel rows),
#   box layouts (the first that covers what is on screen best is used)
TIME7 = [(0, 2), (16, 1), (24, 2), (40, 2), (56, 1), (64, 2), (80, 2)]           # M'SS"CC, small digits
STAGE7 = [(0, 3), (24, 2), (40, 3), (64, 3), (88, 2), (104, 3), (128, 3)]          # M'SS"CC, big digits
def at(x, boxes):
    return [(x + bx, w) for bx, w in boxes]
READOUTS = [
    ("race_time", ["auto_0015"], (40, 64), [at(24, TIME7)]),                       # total time
    ("race_time", ["auto_0015"], (80, 104), [at(24, TIME7)]),                      # lap time
    ("race_time", ["auto_0015"], (344, 368), [[(112, 2), (128, 2), (144, 2)]]),   # speed
    ("position", ["auto_0015"], (40, 80), [[(376, 3), (400, 4)], [(392, 4)]]),
    ("countdown", ["auto_0015"], (80, 112), [[(216, 4), (248, 4)]]),
    ("stage_time", ["auto_0051"], (136, 160), [at(304, STAGE7)]),                 # clear time
    ("stage_time", ["auto_0051"], (200, 224), [at(304, STAGE7)]),                 # total time
    ("stage_time", ["auto_0075"], (216, 240), [at(304, STAGE7)]),                 # stage list
    ("stage_time", ["auto_0075"], (248, 272), [at(304, STAGE7)]),
    ("stage_time", ["auto_0075"], (280, 304), [at(304, STAGE7)]),
    ("stage_time", ["auto_0084"], (232, 256), [at(304, STAGE7)]),
    ("score", ["auto_0090", "auto_0095", "auto_0096", "auto_0099", "auto_0163"], ("list", 120, 312),
     [[(88, 3), (136, 3), (160, 3), (184, 3)] + at(248, TIME7)]),                # rank, initials, time
]


READOUT_KIND = {f: ("list" if rows[0] == "list" else "line") for f, _, rows, _ in READOUTS}


def readout_glyphs(front):
    """key (rel x, rel y, tile) -> [(capture, cells)] and key -> font name, from READOUTS."""
    groups = capture_groups(front)
    name2ci = {c["name"][:9]: i for i, c in enumerate(front)}
    common = collections.Counter((pp, v[0]) for c in front if c["off"] == (0, 0) for pp, v in c["cells"].items())
    inst = collections.defaultdict(list)
    font_of = {}
    def add(font, ci, bx, cs):
        ymin = min(r for _, r in cs)
        key = tuple(sorted((x - bx, y - ymin, front[ci]["cells"][(x, y)][0]) for x, y in cs))
        inst[key].append((ci, cs)); font_of.setdefault(key, font)
    for font, screens, rows, layouts in READOUTS:
        list_lines = []
        # captures of this screen: they share at least half of a reference capture's fixed
        # surroundings (everything outside the readout's boxes), tile for tile
        ry0, ry1 = (rows[1], rows[2]) if rows[0] == "list" else rows
        boxcols = {x // 8 + i for lay in layouts for x, w in lay for i in range(w)}
        def outside(c):
            return {pp: v[0] for pp, v in c["cells"].items() if not (pp[0] in boxcols and ry0 // 8 <= pp[1] < ry1 // 8)}
        # ignore surroundings most screens share (FREE PLAY, (c) SEGA ...): only what is
        # distinctive for this screen counts
        refs = []
        for scr in screens:
            if scr in name2ci:
                ref = outside(front[name2ci[scr]])
                dist = {pp: k for pp, k in ref.items() if common.get((pp, k), 0) <= 0.15 * len(front)}
                refs.append((dist or ref) if rows[0] == "list" else ref)
        cis = []
        for ci, c in enumerate(front):
            if c["off"] != (0, 0):
                continue
            mine = outside(c)
            if any(sum(1 for pp, k in ref.items() if mine.get(pp) == k) >= 0.5 * len(ref) for ref in refs if ref):
                cis.append(ci)
        if rows[0] == "list":
            y0, y1 = rows[1] // 8, rows[2] // 8
        else:
            y0, y1 = rows[0] // 8, rows[1] // 8
        for ci in cis:
            cells = front[ci]["cells"]
            allx = {x // 8 + i for lay in layouts for x, w in lay for i in range(w)}
            region = {(c, r) for (c, r) in cells if c in allx and y0 <= r < y1}
            if not region:
                continue
            if rows[0] == "list":
                bands = []
                for r0, r1, grp in line_cells(region, region, cells):
                    top = min(y for c, r in grp for y in opaque_rows(cells[(c, r)][1], r))
                    bands.append((r0, r1, top % 8, grp))
                list_lines.append((ci, bands))
                continue
            else:
                bands = [(y0, y1 - 1)]
            for r0, r1 in bands:
                here = {(c, r) for c, r in region if r0 <= r <= r1}
                # the box layout that covers most of what is shown
                lay = max(layouts, key=lambda L: (sum(1 for c, r in here if any(x // 8 <= c < x // 8 + w for x, w in L)),
                                                  -sum(w for _, w in L)))
                if len(layouts) > 1 and any(not any(x // 8 <= c < x // 8 + w for x, w in lay) for c, r in here):
                    continue                                   # something else is on screen there
                for x, w in lay:
                    cs = {(c, r) for c, r in here if x // 8 <= c < x // 8 + w}
                    if cs:
                        add(font, ci, x // 8, cs)
        if list_lines:
            phase = collections.Counter(ph for _, bands in list_lines for _, _, ph, _ in bands).most_common(1)[0][0]
            for ci, bands in list_lines:
                cells = front[ci]["cells"]
                for r0, r1, ph, grp in bands:
                    if ph != phase or r0 <= y0 or r1 >= y1 - 1 or r1 - r0 > 3:
                        continue                               # mid-scroll, cut off, or two rows run together
                    lay = layouts[0]
                    for x, w in lay:
                        cs = {(c, r) for (c, r) in grp if x // 8 <= c < x // 8 + w}
                        if cs:
                            add(font, ci, x // 8, cs)
    return inst, font_of


def static_pieces(front, textcells):
    """Everything that is not a font character: whole graphics (bridged components)."""
    out = []
    for ci, c in enumerate(front):
        ox, oy = c["off"]
        race = is_race(c)
        keep = {pp for pp in c["cells"] if (ox + pp[0] * 8, oy + pp[1] * 8) not in textcells.get(ci, ())
                and not (race and (ox + pp[0] * 8, oy + pp[1] * 8) in SPEEDO_REGION)}
        for comp in bridged_components(keep) if keep else []:
            out.append((ci, comp))
    return out


def variants_of(items, pos_of, cap_of, same_colour=None):
    """Keys of items that are only fade / dissolve frames of a fuller item: same size, a
    subset of its pixels, at the same spot within a few captures of it.
    items: key -> rel cells {pos: part}; pos_of/cap_of: key -> [(abs pos)], [(capture idx)]"""
    by_dim = collections.defaultdict(list)
    for k, cells in items.items():
        by_dim[(max(x for x, _ in cells), max(y for _, y in cells))].append(k)
    variant = set()
    for ks in by_dim.values():
        ks.sort(key=lambda k: (-npix(items[k]), -len(cap_of[k])))
        for i, k in enumerate(ks):
            for big in ks[:i]:
                if big in variant or not mask_sub(items[big], items[k]):
                    continue
                # the same outline in another colour family (orange vs red timer digit) is a
                # character of its own, not a fade frame; frames that lose pixels always are
                if same_colour and npix(items[big]) == npix(items[k]) and not same_colour(big, k):
                    continue
                # same outline: a fade only merges colours; a different picture in the same
                # outline (another arrow inside the same sign box) is not a frame of it
                if npix(items[big]) == npix(items[k]) and not all(
                        merged_of(items[big][pp], items[k][pp]) for pp in items[k]):
                    continue
                spots = collections.defaultdict(list)
                for p, ci in zip(pos_of[big], cap_of[big]):
                    spots[p].append(ci)
                if all(any(abs(cj - ci) <= 4 for cj in spots.get(p, ())) for p, ci in zip(pos_of[k], cap_of[k])):
                    variant.add(k); break
    return variant


# =================================================================================================
def main():
    import time
    t_start = time.time()
    layers, hud, zf = sys.argv[1:4]
    cache = sys.argv[4] if len(sys.argv) > 4 else None
    layout_path = os.path.join(hud, "layout.json")
    old = json.load(open(layout_path)) if os.path.exists(layout_path) else {"elements": []}
    if cache and os.path.exists(cache):
        front, back = pickle.load(open(cache, "rb"))
    else:
        front, back = load_caps(layers, "layer2"), load_caps(layers, "layer1")
        choose_offsets(front, offset_anchors(hud, old))
        for c in back:
            c["off"] = (0, 0)
            c["cells"] = {pos: (vkey(part, cols), part, cols) for pos, (_, part, cols) in grid_cells(c["d"], LW, LH, 0, 0).items()}
        if cache:
            pickle.dump((front, back), open(cache, "wb"))
    print(f"{len(front)} front-layer and {len(back)} background-layer captures "
          f"({sum(1 for c in front if c['off'] != (0, 0))} scrolled ones re-aligned)")

    tiles = {}                       # vkey -> {"p": partition hex, "c": [colour hex]}
    def add_tile(k, part, cols):
        tiles.setdefault(k, {"p": part.hex(), "c": [p.hex() for p in cols]})
    occ = collections.defaultdict(lambda: collections.defaultdict(set))
    for layer, caps in ((2, front), (1, back)):
        for c in caps:
            ox, oy = c["off"]
            for (cc, rr), (k, part, cols) in c["cells"].items():
                add_tile(k, part, cols)
                occ[part.hex()]["".join(p.hex() for p in cols)].add(layer * 1000000 + (oy + rr * 8) * 1000 + ox + cc * 8)

    elements = []
    def add_element(name, layout, kind, note="", **extra):
        elements.append(dict(name=name, kind=kind, note=note, layout=layout, **extra))

    # ---- earlier elements: kept as they are, or sources of paintings ---------------------------
    def painted(e):
        p, po = (os.path.join(hud, s, e["name"] + ".png") for s in ("elements", "elements_original"))
        return os.path.exists(p) and os.path.exists(po) and read_png(p)[3] != read_png(po)[3]
    keep_as_is = {}
    sources = []                     # (old element, cells of its original, painted picture)
    for e in old["elements"]:
        n = e["name"]
        if n[0] in "EG" or n.startswith("F01") or n.startswith("F02"):
            keep_as_is[n] = e
        elif painted(e):
            po = os.path.join(hud, "elements_original", n + ".png")
            sources.append((e, cells_from_png(po), read_png(os.path.join(hud, "elements", n + ".png"))))
    in_layout = {e["name"] for e in old["elements"]}
    by_tail = {e["name"].split("_", 1)[1]: e for e in old["elements"] if "_" in e["name"]}
    strays, stray_used = [], []
    for f in sorted(glob.glob(os.path.join(hud, "elements", "*.png"))):
        n = os.path.basename(f)[:-4]
        if n in in_layout:
            continue
        strays.append(n)
        twin = by_tail.get(n.split("_", 1)[1]) if "_" in n else None
        if not twin or twin["name"][0] in "EGB" or twin["name"].startswith(("F01", "F02")):
            continue
        po = os.path.join(hud, "elements_original", twin["name"] + ".png")
        if not os.path.exists(po):
            continue
        pic, opic = read_png(f), read_png(po)
        if pic[:2] != opic[:2] or pic[3] == opic[3]:
            continue
        sources.append((dict(twin, name=n, orig=twin["name"]), cells_from_png(po), pic))
        stray_used.append(n)
    if strays:
        print(f"pictures in elements that were not part of the set: {len(strays)}"
              + (f" (used as paintings of their graphic: {', '.join(stray_used)})" if stray_used else ""))
    sources.sort(key=lambda t: -os.path.getmtime(os.path.join(hud, "elements", t[0]["name"] + ".png")))
    for n, e in keep_as_is.items():
        po = os.path.join(hud, "elements_original", n + ".png")
        if os.path.exists(po):
            for k, part, cols in cells_from_png(po).values():
                add_tile(k, part, cols)

    sp = next((e for n, e in keep_as_is.items() if n[0] == "E" and "_x16_y272" in n), None)
    if sp:
        spc = cells_from_png(os.path.join(hud, "elements_original", sp["name"] + ".png"))
        RACE_DIAL.update({(16 + c * 8, 272 + r * 8): v[1] for (c, r), v in spc.items()})

    # ---- E: the speedometer dial (and other kept instruments) ------------------------------------
    for n, e in keep_as_is.items():
        if n[0] == "E":
            add_element(n, e["layout"], "instrument", e.get("note", "your edit (kept)"), layer=2,
                        x=e.get("x", 0), y=e.get("y", 0))

    # ---- F01: plain font from the ROM -------------------------------------------------------------
    white = bytes.fromhex("ffffffff")
    font_layout = [[None] * 16 for _ in range(6)]
    rom_parts = set()
    for i, part in enumerate(rom_font(zf)):
        if part:
            k = vkey(part, [white]); add_tile(k, part, [white]); font_layout[i // 16][i % 16] = k
            rom_parts.add(part)
    add_element("F01_plain_font", font_layout, "tilefont", "8x8 font, all 96 ASCII characters (space..~), from the program ROM", layer=2)

    # ---- F02: countdown digits - your element, kept exactly as it is -----------------------------
    f02_tiles = set()
    if "F02_countdown_digits" in keep_as_is:
        e = keep_as_is["F02_countdown_digits"]
        add_element(e["name"], e["layout"], "tilefont", e.get("note", ""), layer=2)
        po = os.path.join(hud, "elements_original", e["name"] + ".png")
        f02_tiles = {v[1] for v in cells_from_png(po).values()} if os.path.exists(po) else set()

    # ---- G: gear box states (cells of the dial that change during races) --------------------------
    speedo = next((e for n, e in keep_as_is.items() if n[0] == "E" and "_x16_y272" in n), None)
    race = []
    gear_cells = set()
    if speedo:
        c0, r0 = 2, 34
        dial = {(c0 + c, r0 + r): k for r, row in enumerate(speedo["layout"]) for c, k in enumerate(row) if k}
        for c in front:
            if c["off"] == (0, 0) and sum(1 for pos, k in dial.items() if pos in c["cells"] and c["cells"][pos][0] == k) >= len(dial) * 0.5:
                race.append(c)
        gear_cells = {(10, 42), (11, 42), (12, 42), (10, 43), (11, 43), (12, 43), (10, 44), (11, 44), (12, 44)}
    gstates = []
    for c in race:
        lay = [[c["cells"][(cc, rr)][0] if (cc, rr) in c["cells"] else None for cc in range(10, 13)] for rr in range(42, 45)]
        if lay not in [s[0] for s in gstates]:
            gstates.append((lay, c))
    for i, (lay, c) in enumerate(gstates):
        add_element(f"G{i + 1:02d}_gear_box_x80_y336", lay, "instrument", "gear box state", layer=2, capture=c["name"], x=80, y=336)
    print(f"gear box states: {len(gstates)}")

    # ---- text and fixed graphics --------------------------------------------------------------------
    vk2part = {v[0]: v[1] for c in front for v in c["cells"].values()}
    vk2cols = {v[0]: v[2] for c in front for v in c["cells"].values()}
    def first_cell_abs(ci, cs):
        ox, oy = front[ci]["off"]
        x0 = min(x for x, _ in cs); y0 = min(y for _, y in cs)
        return (ox + x0 * 8, oy + y0 * 8)
    def main_colour(k):
        cnt = collections.Counter()
        for _, _, v in k:
            part, cols = vk2part[v], vk2cols[v]
            for i in part:
                if i:
                    col = cols[i - 1]
                    if col[0] + col[1] + col[2] > 120:          # not the black outline
                        cnt[col[:3]] += 1
        return cnt.most_common(1)[0][0] if cnt else None

    def family(a, b, tol=0.15):
        """Same colour family: shades of one colour (gold / dim gold), not gold vs yellow."""
        if a is None or b is None:
            return a == b
        na = [v / max(max(a), 1) for v in a]; nb = [v / max(max(b), 1) for v in b]
        return all(abs(x - y) < tol for x, y in zip(na, nb))
    def transparency(k):
        tot = len(k) * 64
        return 1 - sum(1 for _, _, v in k for i in vk2part[v] if i) / tot

    ANIMATED = {"stage_time"}       # digits that fade in through several colours: one set
    inst, font_of = readout_glyphs(front)
    gitems = {k: {(x, y): vk2part[v] for x, y, v in k} for k in inst}
    gpos = {k: [first_cell_abs(ci, cs) for ci, cs in v] for k, v in inst.items()}
    gcap = {k: [ci for ci, _ in v] for k, v in inst.items()}
    def mean_hue(k):
        """Average colour of the character's bright pixels, brightness removed."""
        acc = [0.0, 0.0, 0.0]; n = 0
        for _, _, v in k:
            part, cols = vk2part[v], vk2cols[v]
            for i in part:
                if i:
                    col = cols[i - 1]
                    m = max(col[:3])
                    if m > 60:
                        for q in range(3):
                            acc[q] += col[q] / m
                        n += 1
        return [x / n for x in acc] if n else [0, 0, 0]
    def mean_bright(k):
        tot = n = 0
        for _, _, v in k:
            part, cols = vk2part[v], vk2cols[v]
            for i in part:
                if i and max(cols[i - 1][:3]) > 60:
                    tot += max(cols[i - 1][:3]); n += 1
        return tot / n if n else 0
    def same_hue(a, b):
        return all(abs(x - y) < 0.12 for x, y in zip(mean_hue(a), mean_hue(b)))
    for k in variants_of(gitems, gpos, gcap, lambda a, b: font_of[a] in ANIMATED or (same_hue(a, b)
                         and abs(mean_bright(a) - mean_bright(b)) < 0.18 * max(mean_bright(a), mean_bright(b), 1))):
        inst.pop(k)
    # each font split by colour family (orange vs red countdown, gold vs bright score rows);
    # within a family one character per shape - other shades are recoloured from it
    def colour_name(c):
        r, g, b = c
        if max(c) - min(c) < 40:
            return "white" if max(c) > 160 else "grey"
        if b > max(r, g):
            return "blue"
        if g > r * 1.2:
            return "green"
        if g < 0.45 * r:
            return "red"
        if g < 0.75 * r:
            return "orange"
        return "bright" if max(c) > 200 and b > 100 else ("yellow" if max(c) > 200 else "gold")
    fams = collections.defaultdict(list)                  # (font, family colour) -> keys
    fam_hue = {}
    for k in inst:
        if font_of[k] in ANIMATED:
            fams[next((f for f in fams if f[0] == font_of[k]), (font_of[k], main_colour(k)))].append(k)
            continue
        # colour family by average hue of all its pixels (digits shaded red-to-white stay together)
        hk, bk = mean_hue(k), mean_bright(k)
        fam = next((f for f in fams if f[0] == font_of[k] and f in fam_hue
                    and all(abs(x - y) < 0.15 for x, y in zip(hk, fam_hue[f][0]))
                    and abs(bk - fam_hue[f][1]) < 0.18 * max(bk, fam_hue[f][1], 1)), None)
        if fam is None:
            fam = (font_of[k], main_colour(k)); fam_hue[fam] = (hk, bk)
        fams[fam].append(k)
    font_list, font_names = [], []
    main_fam = {}                                         # each readout's main colour family
    for (font, col), ks in sorted(fams.items(), key=lambda t: -sum(len(inst[k]) for k in t[1])):
        main_fam.setdefault(font, col)
    for (font, col), ks in sorted(fams.items(), key=lambda t: -sum(len(inst[k]) for k in t[1])):
        shapes = collections.defaultdict(list)
        for k in ks:      # same shape = same character (recoloured); colour-cycling digits: same outline
            if font in ANIMATED:
                shapes[tuple((x, y, bytes(1 if i else 0 for i in vk2part[v])) for x, y, v in k)].append(k)
            else:
                shapes[tuple((x, y, vk2part[v]) for x, y, v in k)].append(k)
        best = []
        common_col = collections.Counter(main_colour(k) for k in ks for _ in inst[k]).most_common(1)[0][0]
        for kk in shapes.values():
            if font in ANIMATED:                              # colours cycle: the brightest frame
                b0 = max(kk, key=lambda k: (sum(main_colour(k) or (0, 0, 0)), len(inst[k])))
            else:
                b0 = max(kk, key=lambda k: len(inst[k]))
            for k in kk:
                if k is not b0:
                    inst[b0] += inst[k]
            best.append(b0)
        # pieces of characters clipped at the edge of a list window
        rels = {k: {(x, y): vk2part[v] for x, y, v in k} for k in best}
        best = [k for k in best if READOUT_KIND.get(font) != "list" or npix(rels[k]) <= 24 or not any(b is not k and npix(rels[b]) > npix(rels[k])
                and any(mask_sub_at(rels[b], rels[k], dx, dy) for dx in (-1, 0, 1) for dy in range(3)) for b in best)]
        if READOUT_KIND.get(font) == "list":                # one row of a clipped character
            best = [k for k in best if max(y for _, y, _ in k) > 0 or npix(rels[k]) <= 24]
        moved = sum(1 for k in best if len({first_cell_abs(ci, cs)[0] for ci, cs in inst[k]}) >= 2)
        if os.environ.get("HUD_DEBUG"):
            print("  family", font, col, "chars", len(best), "seen", sum(len(inst[k]) for k in best), "moved", moved,
                  "main" if main_fam[font] == col else "")
        if len(best) >= 3 and (main_fam[font] == col or (READOUT_KIND.get(font) == "list" and len(best) >= 4)
                               or (moved >= 2 and len(best) >= 4
                                                          and sum(len(inst[k]) for k in best) >= 10)):
            font_list.append(best)
            font_names.append(f"{font}_{colour_name(col) if col else 'plain'}")
    textcells = collections.defaultdict(set)
    for ks in font_list:
        for k in ks:
            for ci, cs in inst[k]:
                ox, oy = front[ci]["off"]
                textcells[ci] |= {(ox + x * 8, oy + y * 8) for x, y in cs}
    static = static_pieces(front, textcells)
    single = []
    def colouring(k):
        ci, cs = inst[k][0]
        for x, y in cs:
            add_tile(*front[ci]["cells"][(x, y)])
        return k

    nf = 2
    for ks, fname in zip(font_list, font_names):
        ks.sort(key=lambda k: (max(y for _, y, _ in k), -len(inst[k])))
        nf += 1
        lays = [colouring(k) for k in ks]
        # pack the characters in rows of up to 48 cells, one empty cell between them
        rows, cur, curw = [], [], 0
        for lay in lays:
            w = max(x for x, _, _ in lay) + 1
            if cur and curw + w > 48:
                rows.append(cur); cur, curw = [], 0
            cur.append(lay); curw += w + 1
        rows.append(cur)
        sheet, boxes, top = [], [], 0
        width = max(sum(max(x for x, _, _ in l) + 2 for l in row) - 1 for row in rows)
        for row in rows:
            h = max(max(y for _, y, _ in l) + 1 for l in row)
            block = [[None] * width for _ in range(h)]
            x = 0
            for lay in row:
                w = max(xx for xx, _, _ in lay) + 1; gh = max(y for _, y, _ in lay) + 1
                for xx, yy, k in lay:
                    block[yy][x + xx] = k
                boxes.append([x, top, w, gh])
                x += w + 1
            sheet += block + [[None] * width]
            top += h + 1
        sheet = sheet[:-1]
        ex = front[inst[ks[0]][0][0]]["name"]
        add_element(f"F{nf:02d}_{fname}", sheet, "font", f"{len(ks)} characters, e.g. as on {ex}", layer=2, glyphs=boxes)
    print(f"fonts found: {len(font_list)} ({sum(len(k) for k in font_list)} characters)")

    # ---- fixed graphics (front layer): each once, from its steadiest frame --------------------------
    seen = collections.Counter()
    for c in front:
        ox, oy = c["off"]
        for (x, y), v in c["cells"].items():
            seen[(ox + x * 8, oy + y * 8, v[0])] += 1
    gfx = collections.defaultdict(list)        # shape layout -> [(score, ci, cells)]
    def add_gfx(ci, cs):
        c = front[ci]; ox, oy = c["off"]
        x0 = min(x for x, _ in cs); y0 = min(y for _, y in cs)
        key = tuple(sorted((x - x0, y - y0, c["cells"][(x, y)][0]) for x, y in cs))
        score = sum(seen[(ox + x * 8, oy + y * 8, c["cells"][(x, y)][0])] for x, y in cs)
        gfx[key].append((score, ci, cs))
    for ci, cs in static:
        if len(cs) == 1 and seen[(front[ci]["off"][0] + min(cs)[0] * 8, front[ci]["off"][1] + min(cs)[1] * 8,
                                  front[ci]["cells"][min(cs)][0])] < 2:
            continue                                   # a lone one-off cell (glitter)
        if all(front[ci]["cells"][p][1] in rom_parts for p in cs):
            continue                                   # plain ROM-font text: F01 covers it
        add_gfx(ci, cs)
    for k in single:                                   # lone characters: graphics of their own
        for ci, cs in inst[k]:
            add_gfx(ci, cs)
    gitems = {k: {(x, y): vk2part[v] for x, y, v in k} for k in gfx}
    gpos = {k: [first_cell_abs(ci, cs) for _, ci, cs in v] for k, v in gfx.items()}
    gcap = {k: [ci for _, ci, _ in v] for k, v in gfx.items()}
    var = variants_of(gitems, gpos, gcap)
    order = sorted((k for k in gfx if k not in var), key=lambda k: (-max(s for s, _, _ in gfx[k]) * len(gfx[k]), min(gcap[k])))
    ns = 0
    for k in order:
        score, ci, cs = max(gfx[k], key=lambda t: (t[0], -t[1]))
        c = front[ci]; ox, oy = c["off"]
        x0 = min(x for x, _ in cs); y0 = min(y for _, y in cs)
        x1 = max(x for x, _ in cs); y1 = max(y for _, y in cs)
        lay = [[c["cells"][(x, y)][0] if (x, y) in cs else None for x in range(x0, x1 + 1)] for y in range(y0, y1 + 1)]
        for p in cs:
            add_tile(*c["cells"][p])
        ns += 1
        add_element(f"S{ns:03d}_{c['name']}_x{ox + x0 * 8}_y{oy + y0 * 8}", lay, "graphic", layer=2,
                    capture=c["name"], x=ox + x0 * 8, y=oy + y0 * 8)
    print(f"fixed graphics (front layer): {ns} (fade / dissolve frames left out: {len(var)})")

    # ---- backgrounds: whole pictures; graphics on top of a shared backdrop are their own ----------
    fam = []                                          # [[capture...]] sharing >= 70% exact tiles
    for c in back:
        s = {(p, v[0]) for p, v in c["cells"].items()}
        for f_ in fam:
            s2 = {(p, v[0]) for p, v in f_[0]["cells"].items()}
            if len(s & s2) >= 0.7 * min(len(s), len(s2)):
                f_.append(c); break
        else:
            fam.append([c])
    old_b = {e.get("capture"): e["name"] for e in old["elements"] if e["name"][0] == "B"}
    nb = 0
    nsb = 0
    used_b = set()
    for f_ in fam:
        # backdrop = the most common tile at each position
        allp = set().union(*[set(c["cells"]) for c in f_])
        base = {}
        for p in allp:
            cnt = collections.Counter(c["cells"][p][0] for c in f_ if p in c["cells"])
            base[p] = cnt.most_common(1)[0][0]
        # the plain backdrop: the capture whose pattern repeats most cleanly (graphics on top
        # break the repeat), e.g. B08 rather than B07 with its menu buttons
        def periodic(c):
            best = 0
            for per in range(4, 32):
                best = max(best, sum(1 for (x, y), v in c["cells"].items()
                                     if (x + per, y) in c["cells"] and c["cells"][(x + per, y)][0] == v[0]))
            return best
        rep = max(f_, key=lambda c: (periodic(c), c["name"])) if len(f_) > 1 else f_[0]
        base = {p: v[0] for p, v in rep["cells"].items()}
        name = old_b.get(rep["name"])                 # same name as before, so paintings stay
        if not name or name in used_b:
            taken = {int(n[1:3]) for n in list(old_b.values()) + list(used_b)}
            nb = next(i for i in range(1, 100) if i not in taken)
            name = f"B{nb:02d}_{rep['name']}"
        used_b.add(name)
        cols = max(cc for cc, _ in rep["cells"]) + 1; rows = max(r for _, r in rep["cells"]) + 1
        lay = [[rep["cells"][(cc, r)][0] if (cc, r) in rep["cells"] else None for cc in range(cols)] for r in range(rows)]
        for v in rep["cells"].values():
            add_tile(*v)
        # anchors for recognising it: cells every capture of the family shares
        shared = [p for p in rep["cells"] if all(p in c["cells"] and c["cells"][p][0] == rep["cells"][p][0] for c in f_)]
        add_element(name, lay, "picture", "whole background picture", layer=1, capture=rep["name"], x=0, y=0,
                    anchor_cells=sorted(shared))
        # graphics on top of the backdrop in the other captures
        for c in f_:
            diff = {p for p, v in c["cells"].items() if base.get(p) != v[0]}
            for cs in bridged_components(diff) if diff else []:
                if len(cs) < 2:
                    continue
                x0 = min(x for x, _ in cs); y0 = min(y for _, y in cs)
                x1 = max(x for x, _ in cs); y1 = max(y for _, y in cs)
                lay2 = [[c["cells"][(x, y)][0] if (x, y) in cs else None for x in range(x0, x1 + 1)] for y in range(y0, y1 + 1)]
                if any(e["layout"] == lay2 and e.get("layer") == 1 for e in elements):
                    continue
                for p in cs:
                    add_tile(*c["cells"][p])
                nsb += 1
                ns += 1
                add_element(f"S{ns:03d}_{c['name']}_x{x0 * 8}_y{y0 * 8}", lay2, "graphic", "on the background layer",
                            layer=1, capture=c["name"], x=x0 * 8, y=y0 * 8)
    print(f"background pictures: {len(fam)}; graphics on backdrops: {nsb}")

    # ---- carry paintings over from earlier elements -----------------------------------------------
    by_vkey = collections.defaultdict(list)
    for si, (e, cells, pic) in enumerate(sources):
        for p, v in cells.items():
            by_vkey[v[0]].append((si, p))
    carried = collections.Counter()
    homed = set()                                     # earlier paintings that found their element
    paint = {}                                        # element name -> {(c, r): 32x32 RGBA block}
    def block(pic, c, r):
        W, H, bpp, d = pic
        T = CELL * SCALE
        out = bytearray(T * T * 4)
        for y in range(T):
            for x in range(T):
                o = ((r * T + y) * W + c * T + x) * bpp
                out[(y * T + x) * 4:(y * T + x) * 4 + 4] = bytes(d[o:o + 4]) if bpp == 4 else bytes(d[o:o + 3]) + b"\xff"
        return bytes(out)
    orig_cache = {}
    def orig_block(si, c, r):
        e = sources[si][0]
        if si not in orig_cache:
            orig_cache[si] = read_png(os.path.join(hud, "elements_original", e.get("orig", e["name"]) + ".png"))
        return block(orig_cache[si], c, r)
    psq_cache = {}
    def painted_squares(si):
        """{(col, row): 32x32 block} of the squares painted in an earlier picture."""
        if si not in psq_cache:
            pic = sources[si][2]
            d = {}
            for r in range(pic[1] // (CELL * SCALE)):
                for c in range(pic[0] // (CELL * SCALE)):
                    b = block(pic, c, r)
                    if b != orig_block(si, c, r):
                        d[(c, r)] = b
            psq_cache[si] = d
        return psq_cache[si]
    for e in elements:
        if e["name"] in keep_as_is or e["kind"] == "tilefont":
            continue
        boxes = e.get("glyphs") or [[0, 0, len(e["layout"][0]), len(e["layout"])]]
        for bx, by, bw, bh in boxes:
            cells = {(x, y): e["layout"][by + y][bx + x] for y in range(bh) for x in range(bw) if e["layout"][by + y][bx + x]}
            if not cells:
                continue
            per_src = {}                              # source -> its best placement over this box
            anchor = next(iter(sorted(cells, key=lambda p: len(by_vkey.get(cells[p], ())) or 1e9)))
            for si, sp in by_vkey.get(cells[anchor], ()):
                dx, dy = sp[0] - anchor[0], sp[1] - anchor[1]
                scells = sources[si][1]
                hit = [p for p, k in cells.items() if scells.get((p[0] + dx, p[1] + dy), (None,))[0] == k]
                if si not in per_src or len(hit) > len(per_src[si][1]):
                    per_src[si] = ((dx, dy), hit)
            cands = [(si, d, hit) for si, (d, hit) in per_src.items() if len(hit) >= max(1, len(cells) * 0.6)]
            if not cands:
                continue
            cands.sort(key=lambda t: (t[0], -len(t[2])))  # sources are newest first
            for si, _, _ in cands:
                homed.add(sources[si][0]["name"])
            for ty in range(bh):
                for tx in range(bw):
                    mine = e["layout"][by + ty][bx + tx]
                    for si, (dx, dy), hit in cands:
                        sw, sh = sources[si][2][0] // (CELL * SCALE), sources[si][2][1] // (CELL * SCALE)
                        sc, sr = tx + dx, ty + dy
                        if not (0 <= sc < sw and 0 <= sr < sh):
                            continue
                        # only squares showing the same tile, or squares empty in this picture
                        # (your painting past the outline) - never a square that shows something else
                        theirs = sources[si][1].get((sc, sr), (None,))[0]
                        if mine != theirs:
                            continue          # (an empty square only takes paint that was past the
                                              # outline there too, never another graphic's squares)
                        if mine is None and len(hit) < 0.6 * len(sources[si][1]):
                            continue          # paint past the outline only comes from a picture of
                                              # this graphic, not from a bigger screen around it
                        b = painted_squares(si).get((sc, sr))
                        if b is not None:
                            paint.setdefault(e["name"], {})[(bx + tx, by + ty)] = b
                            carried[sources[si][0]["name"]] += 1
                            break                     # newest painting of this square wins

    # paintings that found no new element keep an element of their own (your picture as it is)
    rescued = {}
    def lay_key(cells_rel):
        if not cells_rel:
            return None
        x0 = min(x for x, _ in cells_rel); y0 = min(y for _, y in cells_rel)
        return tuple(sorted((x - x0, y - y0, k) for (x, y), k in cells_rel.items()))
    have = set()
    for e2 in elements:
        have.add((e2.get("layer", 2), lay_key({(c, r): k for r, row in enumerate(e2["layout"]) for c, k in enumerate(row) if k})))
    for e, cells, pic in sources:
        if e["name"] in carried or e["name"] in homed or e["name"][0] in "B":
            continue
        key = (e.get("layer", 2), lay_key({pp: v[0] for pp, v in cells.items()}))
        if key in have:
            homed.add(e["name"]); continue            # that graphic is already an element
        have.add(key)
        ns += 1
        rest = e["name"].split("_", 1)[1] if "_" in e["name"] else e["name"]
        name = f"S{ns:03d}_{rest}"
        W_, H_ = pic[0] // (CELL * SCALE), pic[1] // (CELL * SCALE)
        lay = [[cells[(c, r)][0] if (c, r) in cells else None for c in range(W_)] for r in range(H_)]
        for v in cells.values():
            add_tile(*v)
        add_element(name, lay, "graphic", "your earlier painting, kept as it was", layer=e.get("layer", 2),
                    x=e.get("x", 0), y=e.get("y", 0))
        rescued[name] = (open(os.path.join(hud, "elements", e["name"] + ".png"), "rb").read(),
                         open(os.path.join(hud, "elements_original", e.get("orig", e["name"]) + ".png"), "rb").read())
        carried[e["name"]] += len(cells)

    # ---- write ---------------------------------------------------------------------------------------
    names = {e["name"] for e in elements}
    keep_files = names
    oe = os.path.join(hud, "old_edits")
    def changed_meanwhile(f):
        return os.path.exists(f) and os.path.getmtime(f) > t_start
    untouched = []
    def unpainted(n):
        po = os.path.join(hud, "elements_original", n + ".png")
        try:
            return os.path.exists(po) and read_png(os.path.join(hud, "elements", n + ".png"))[3] == read_png(po)[3]
        except Exception:
            return False
    def to_old_edits(f):
        os.makedirs(oe, exist_ok=True)
        dst = os.path.join(oe, os.path.basename(f))
        if os.path.exists(dst):
            if open(dst, "rb").read() == open(f, "rb").read():
                os.remove(f); return
            stamp = time.strftime("%Y%m%d-%H%M", time.localtime(os.path.getmtime(f)))
            dst = os.path.join(oe, os.path.basename(f)[:-4] + f"_saved{stamp}.png")
            k = 2
            while os.path.exists(dst):
                dst = os.path.join(oe, os.path.basename(f)[:-4] + f"_saved{stamp}_{k}.png"); k += 1
        shutil.move(f, dst)
    source_names = {s[0]["name"] for s in sources}
    for sub in ("elements", "elements_original"):
        os.makedirs(os.path.join(hud, sub), exist_ok=True)
        gone = []
        for f in glob.glob(os.path.join(hud, sub, "*.png")):
            n = os.path.basename(f)[:-4]
            if n not in keep_files:
                if sub == "elements" and (changed_meanwhile(f) or n in source_names or not unpainted(n)):
                    to_old_edits(f)
                else:
                    gone.append(f)
        for f in gone:                                # originals last checked above, then removed
            os.remove(f)
    tile_px = {k: render_tile(bytes.fromhex(v["p"]), [bytes.fromhex(x) for x in v["c"]]) for k, v in tiles.items()}
    painted_now = 0
    replaced = []
    for e in elements:
        n = e["name"]
        p, po = (os.path.join(hud, s, n + ".png") for s in ("elements", "elements_original"))
        if n in keep_as_is and os.path.exists(p):
            continue                                  # your picture and its original stay as they are
        if changed_meanwhile(p):
            untouched.append(n); continue             # you saved it while this was running: leave it
        if n in rescued:
            open(p, "wb").write(rescued[n][0]); open(po, "wb").write(rescued[n][1])
            continue
        prev = None                                   # your painted picture under this name, if any
        if os.path.exists(p) and os.path.exists(po):
            try:
                if open(p, "rb").read() != open(po, "rb").read():
                    a_, b_ = read_png(p), read_png(po)
                    if a_[3] != b_[3]:
                        prev = a_
            except Exception:
                prev = None
        W, H, px = render_layout(e["layout"], tile_px, SCALE)
        if e["kind"] == "picture" and os.path.exists(p) and os.path.exists(po) and read_png(p)[3] != read_png(po)[3]:
            write_png(po, W, H, 4, px)                # an edited background picture keeps your painting
            continue
        if n.startswith("F02") and os.path.exists(p) and os.path.exists(po) and read_png(p)[3] != read_png(po)[3] \
                and read_png(p)[:2] == (W, H):
            write_png(po, W, H, 4, px)                # countdown digits: new original, your painting kept
            continue
        write_png(po, W, H, 4, px)
        if n in paint:
            T = CELL * SCALE
            buf = bytearray(px)
            for (c, r), b in paint[n].items():
                for y in range(T):
                    o = ((r * T + y) * W + c * T) * 4
                    buf[o:o + T * 4] = b[y * T * 4:(y + 1) * T * 4]
            px = bytes(buf); painted_now += 1
        if prev is not None and not (prev[:3] == (W, H, 4) and prev[3] == px):
            to_old_edits(p)                           # the earlier version stays in old_edits
            replaced.append(n)
        write_png(p, W, H, 4, px)
    used = {k for e in elements for row in e["layout"] for k in row if k}
    json.dump(dict(version=4, cell=CELL, export_scale=SCALE, elements=elements,
                   tiles={k: v for k, v in tiles.items() if k in used}), open(layout_path, "w"))
    json.dump({p: {c: sorted(s) for c, s in v.items()} for p, v in occ.items()},
              open(os.path.join(hud, "occurrences.json"), "w"), separators=(",", ":"))
    with open(os.path.join(hud, "known.bin"), "wb") as fh:          # every tile seen (scroll detection)
        for p, v in occ.items():
            for ch in v:
                b = bytes.fromhex(p) + bytes.fromhex(ch)
                h = 1469598103934665603
                for x in b:
                    h = ((h ^ x) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
                fh.write(struct.pack("<Q", h))
    if replaced:
        print(f"painted pictures that came out different this run ({len(replaced)}) - the previous versions "
              f"are in old_edits: " + ", ".join(replaced))
    if untouched:
        print("saved by you while this ran, left as they are (re-run to fold them in): " + ", ".join(untouched))
    kinds = collections.Counter(e["kind"] for e in elements)
    print(f"{len(elements)} elements {dict(kinds)}, {len(used)} distinct tiles -> {os.path.join(hud, 'elements')}")
    print(f"paintings carried over into {painted_now} elements: " + ", ".join(f"{n} ({k} cells)" for n, k in sorted(carried.items())))
    left = [s[0]["name"] for s in sources if s[0]["name"] not in carried and s[0]["name"] not in homed and s[0]["name"] not in names]
    if left:
        print("earlier paintings not matched to a new element (kept in old_edits): " + ", ".join(left))


if __name__ == "__main__":
    main()
