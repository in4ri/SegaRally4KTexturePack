r"""HUD (2D tile layer) artwork: export editable elements, split edits back to tiles.

The native port draws the Model 2 front tile layer (HUD, menu text, "START!") into a
496x384 image every frame. The proxy's Home capture saves those images to
texdump\layers. This tool turns them into whole, editable pictures and back:

  export  Cuts every captured front-layer screen into 8x8 tiles, groups touching
          tiles into elements (a line of text, the rev counter, "START!", a time
          readout), and writes each element as one PNG at 4x, laid out as in-game.
          Elements whose tiles are all already in an earlier element are skipped,
          so each tile appears in as few pictures as possible. layout.json records
          which tile sits in which square of each element.
            HUD\elements\           <- edit these (keep the size, any integer scale is fine
                                       if you resize the whole image evenly)
            HUD\elements_original\  untouched copies, used to see what you changed
            HUD\layout.json

  split   Reads HUD\elements\, cuts each picture back into its tiles, keeps only the
          tiles that differ from the original, and writes HUD\tiles\<tile id>.png
          plus HUD\tiles.json (the proxy loads these). A tile edited differently in
          two elements is reported; the first one wins.

usage:
  python -I hud_tiles.py export <texdump\layers dir> <HUD dir>
  python -I hud_tiles.py split  <HUD dir>
"""
import sys, os, glob, json, hashlib, shutil
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pngio import read_png, write_png

CELL = 8
SPRITE_KINDS = ("screen", "repeat", "edited", "gear")   # graphics with a fixed screen position
SCALE = 4

def tile_id(blk):
    return hashlib.md5(blk).hexdigest()[:12]

def cells_of(w, h, d, ox, oy):
    """{(col,row): tile bytes} for non-empty cells on the grid starting at (ox,oy)."""
    out = {}
    for row, cy in enumerate(range(oy, h - CELL + 1, CELL)):
        for col, cx in enumerate(range(ox, w - CELL + 1, CELL)):
            blk = b"".join(d[((cy + y) * w + cx) * 4:((cy + y) * w + cx + CELL) * 4] for y in range(CELL))
            if any(blk[i + 3] for i in range(0, len(blk), 4)):
                out[(col, row)] = blk
    return out

def best_offset(w, h, d):
    """The layer normally sits on the (0,0) grid; only use another offset when it is
    clearly better (>= 10% fewer distinct tiles), e.g. for a scrolled screen."""
    base = len(set(cells_of(w, h, d, 0, 0).values()))
    best = (base, 0, 0)
    for oy in range(CELL):
        for ox in range(CELL):
            if (ox, oy) == (0, 0):
                continue
            n = len(set(cells_of(w, h, d, ox, oy).values()))
            if n < best[0]:
                best = (n, ox, oy)
    if best[0] > base * 0.9:
        return 0, 0
    return best[1], best[2]

def components(cells):
    """Group cells into elements: 8-connected, bridging single empty cells across a row (word gaps)."""
    left = set(cells)
    groups = []
    while left:
        seed = left.pop()
        grp, todo = {seed}, [seed]
        while todo:
            c, r = todo.pop()
            for dc in (-2, -1, 0, 1, 2):
                for dr in (-1, 0, 1):
                    if abs(dc) == 2 and dr != 0:
                        continue
                    n = (c + dc, r + dr)
                    if n in left:
                        left.remove(n); grp.add(n); todo.append(n)
        groups.append(grp)
    return groups

def render(layout, tiles, scale):
    """layout: rows of tile ids or None -> RGBA bytes at scale."""
    rows, cols = len(layout), len(layout[0])
    W, H = cols * CELL * scale, rows * CELL * scale
    px = bytearray(W * H * 4)
    for r, line in enumerate(layout):
        for c, tid in enumerate(line):
            if not tid:
                continue
            blk = tiles[tid]
            for y in range(CELL * scale):
                for x in range(CELL * scale):
                    i = ((y // scale) * CELL + x // scale) * 4
                    o = (((r * CELL * scale) + y) * W + c * CELL * scale + x) * 4
                    px[o:o + 4] = blk[i:i + 4]
    return W, H, bytes(px)

def export(layers_dir, hud):
    shots = {}
    for f in sorted(glob.glob(os.path.join(layers_dir, "*layer2_*.png"))):
        w, h, bpp, d = read_png(f)
        if bpp != 4 or not any(d[i] for i in range(3, len(d), 4)):
            continue
        shots.setdefault(hashlib.md5(d).digest(), (os.path.basename(f)[:6], w, h, d))
    tiles, elements, covered, seen_layouts = {}, [], set(), set()
    for name, w, h, d in shots.values():
        # One grid for everything: the captured screens are not scrolled, and mixing
        # grids cuts the same text into different tiles (duplicated work).
        ox, oy = 0, 0
        cells = cells_of(w, h, d, ox, oy)
        for grp in sorted(components(cells), key=lambda g: (min(r for _, r in g), min(c for c, _ in g))):
            c0, c1 = min(c for c, _ in grp), max(c for c, _ in grp)
            r0, r1 = min(r for _, r in grp), max(r for _, r in grp)
            layout = []
            for r in range(r0, r1 + 1):
                line = []
                for c in range(c0, c1 + 1):
                    if (c, r) in grp:
                        tid = tile_id(cells[(c, r)])
                        tiles[tid] = cells[(c, r)]
                        line.append(tid)
                    else:
                        line.append(None)
                layout.append(line)
            ids = {t for line in layout for t in line if t}
            key = json.dumps(layout)
            if key in seen_layouts or ids <= covered:
                continue
            seen_layouts.add(key)
            covered |= ids
            elements.append(dict(name=f"E{len(elements) + 1:03d}_{name}_x{ox + c0 * CELL}_y{oy + r0 * CELL}",
                                 capture=name, x=ox + c0 * CELL, y=oy + r0 * CELL, grid_offset=[ox, oy],
                                 layout=layout))
    for sub in ("elements", "elements_original"):
        os.makedirs(os.path.join(hud, sub), exist_ok=True)
    for e in elements:
        W, H, px = render(e["layout"], tiles, SCALE)
        for sub in ("elements", "elements_original"):
            p = os.path.join(hud, sub, e["name"] + ".png")
            if sub == "elements" and os.path.exists(p):
                continue                      # never overwrite your edits
            write_png(p, W, H, 4, px)
    with open(os.path.join(hud, "layout.json"), "w") as fh:
        json.dump(dict(cell=CELL, export_scale=SCALE, elements=elements,
                       tiles={k: v.hex() for k, v in tiles.items() if k in covered}), fh)
    print(f"{len(shots)} distinct front-layer screens -> {len(elements)} elements covering {len(covered)} tiles")
    print(f"edit: {os.path.join(hud, 'elements')}")

def _compatible(fine, coarse):
    m = {}
    for a, b in zip(fine, coarse):
        if (a == 0) != (b == 0):
            return False
        if a and m.setdefault(a, b) != b:
            return False
    return True

def write_variants(hud, meta, index):
    """Version 3: other colourings of each edited tile, from occurrences.json.
      "= <tile id> <n> <shape> <colours>"  same graphic in another colour (seen at the same
                                           spot: flashing / fading) -> use the edited tile
      "= - <n> <shape> <colours>"          an unrelated graphic that only shares the outline
                                           -> leave it alone
    The proxy picks, for a cell on screen, the entry whose colours are closest."""
    p = os.path.join(hud, "occurrences.json")
    if not os.path.exists(p):
        return
    occ = json.load(open(p))
    by_mask = {}
    for ph in occ:
        part = bytes.fromhex(ph)
        by_mask.setdefault(bytes(1 if v else 0 for v in part), []).append((ph, part))
    font = {tid for tid, v in index.items() if v["from_element"].startswith("F01_")}
    edited_cols = {}                       # (shape, colours) -> tile id, first wins
    for tid, v in index.items():
        o = v["original"]
        if o and not all(x == 1 for x in bytes.fromhex(o["p"])):
            edited_cols.setdefault((o["p"], "".join(o["c"])), tid)
    lines, allowed, blocked = {}, 0, 0
    for (ph, ch), tid in edited_cols.items():
        part = bytes.fromhex(ph)
        mine = set(occ.get(ph, {}).get(ch, []))
        mask = bytes(1 if v else 0 for v in part)
        for ph2, part2 in by_mask.get(mask, []):
            if ph2 != ph and not _compatible(part, part2):
                continue
            n2 = max(part2)
            for ch2, pos in occ[ph2].items():
                key = (ph2, ch2)
                if key in edited_cols or key in lines:
                    continue
                if tid in font and n2 == 1 or mine & set(pos):
                    lines[key] = tid; allowed += 1
                else:
                    lines[key] = "-"
    # an unrelated graphic's colouring may be claimed by a later edited tile at its spot
    for key, t in lines.items():
        blocked += t == "-"
    with open(os.path.join(hud, "tiles.txt"), "a") as fh:
        for (ph2, ch2), t in lines.items():
            fh.write(f"= {t} {len(ch2) // 8} {ph2} {ch2}\n")
    print(f"  colour variants: {allowed} of the same graphic (recoloured), {blocked} of other graphics (left alone)")

def picture_anchors(hud, meta):
    """Edited background pictures -> {name: anchor cells}. Same-size or whole-number-scaled
    edits of a background element are drawn over the whole layer as one image."""
    pics = {}
    for e in meta["elements"]:
        if e.get("kind") != "background":
            continue
        p = os.path.join(hud, "elements", e["name"] + ".png")
        po = os.path.join(hud, "elements_original", e["name"] + ".png")
        if not (os.path.exists(p) and os.path.exists(po)):
            continue
        a, b = read_png(p), read_png(po)
        if a[:2] == b[:2] and a[2] == b[2] and a[3] == b[3]:
            continue
        cand = [(c, r, k) for r, row in enumerate(e["layout"]) for c, k in enumerate(row)
                if k and not all(x == 1 for x in bytes.fromhex(meta["tiles"][k]["p"]))]
        step = max(1, len(cand) // 24)
        anchors = cand[::step][:24]
        if len(anchors) < 8:
            print(f"  {e['name']}: too few distinctive cells to recognise it, skipped")
            continue
        pics[e["name"]] = anchors
    return pics

def split(hud):
    meta = json.load(open(os.path.join(hud, "layout.json")))
    if meta.get("version", 1) >= 4:
        return split4(hud, meta)
    out_dir = os.path.join(hud, "tiles")
    os.makedirs(out_dir, exist_ok=True)
    edited, conflicts, index, sprites, shared_use = {}, [], {}, {}, set()
    pics = picture_anchors(hud, meta) if meta.get("version", 1) >= 2 else {}
    for e in meta["elements"]:
        p = os.path.join(hud, "elements", e["name"] + ".png")
        po = os.path.join(hud, "elements_original", e["name"] + ".png")
        if not os.path.exists(p) or e["name"] in pics:
            continue          # edited whole pictures are drawn as one image, not cut into tiles
        W, H, bpp, d = read_png(p)
        _, _, _, od = read_png(po)
        rows, cols = len(e["layout"]), len(e["layout"][0])
        if W % (cols * CELL) or H % (rows * CELL) or W // (cols * CELL) != H // (rows * CELL):
            print(f"  {e['name']}: size {W}x{H} is not an even multiple of {cols * CELL}x{rows * CELL}, skipped")
            continue
        s = W // (cols * CELL)
        same_size = (W, H) == (cols * CELL * meta["export_scale"], rows * CELL * meta["export_scale"])
        T = CELL * s
        for r, line in enumerate(e["layout"]):
            for c, tid in enumerate(line):
                if not tid:
                    continue
                blk = bytearray(T * T * 4)
                changed = not same_size
                for y in range(T):
                    for x in range(T):
                        sx, sy = c * T + x, r * T + y
                        if bpp == 4:
                            v = d[(sy * W + sx) * 4:(sy * W + sx) * 4 + 4]
                        else:
                            v = d[(sy * W + sx) * bpp:(sy * W + sx) * bpp + 3] + b"\xff"
                        blk[(y * T + x) * 4:(y * T + x) * 4 + 4] = v
                        if same_size and not changed and v != od[(sy * W + sx) * 4:(sy * W + sx) * 4 + 4]:
                            changed = True
                if e.get("kind") in SPRITE_KINDS and "x" in e:
                    sprites.setdefault(e["name"], (e, []))[1].append((r, c, tid, bytes(blk) if changed else None, T))
                if not changed:
                    continue
                if not (e.get("kind") in SPRITE_KINDS and "x" in e):
                    shared_use.add(tid)
                if tid in edited:
                    if edited[tid][1] != bytes(blk):
                        conflicts.append((tid, edited[tid][0], e["name"]))
                    continue
                edited[tid] = (e["name"], bytes(blk), T)
    for tid, (src, blk, T) in edited.items():
        write_png(os.path.join(out_dir, tid + ".png"), T, T, 4, blk)
        index[tid] = dict(size=T, from_element=src, original=meta["tiles"].get(tid))
    with open(os.path.join(hud, "tiles.json"), "w") as fh:
        json.dump(dict(cell=CELL, tiles=index), fh, indent=0)
    # plain list for the proxy: "<tile id> <size> <original 8x8 RGBA as hex>".
    # Tiles whose original is one flat colour are left out: they match plain blocks
    # all over unrelated screens, so replacing them would spread the edit everywhere.
    # Version 2 (hud_organise.py): "<id> <size> <n colours> <shape hex, 64 bytes> <colours hex>"
    # - the proxy matches cells by shape and recolours the HD tile from these colours
    #   to whatever colours the game is currently using (flashing / fading text).
    flat = 0
    v2 = meta.get("version", 1) >= 2
    # tiles painted only inside placed graphics are drawn only there (sprites.txt), never
    # matched elsewhere on screen
    placed_only = {tid for tid, (src, _, _) in edited.items() if tid not in shared_use and src in sprites}
    shared_index = {tid: v for tid, v in index.items() if tid not in placed_only}
    with open(os.path.join(hud, "tiles.txt"), "w") as fh:
        for tid, v in shared_index.items():
            o = v["original"]
            if not o:
                continue
            if v2:
                if all(x == 1 for x in bytes.fromhex(o["p"])):
                    flat += 1
                    continue
                fh.write(f"{tid} {v['size']} {len(o['c'])} {o['p']} {''.join(o['c'])}\n")
                continue
            if len({o[i:i + 8] for i in range(0, len(o), 8)}) == 1:
                flat += 1
                continue
            fh.write(f"{tid} {v['size']} {o}\n")
    if flat:
        print(f"  {flat} edited tiles are a single flat colour in the original and are not used in-game")
    if meta.get("version", 1) >= 3:
        write_variants(hud, meta, shared_index)
    # Whole background pictures (kind "background", version 2): the proxy recognises the
    # picture from anchor cells and draws the edited image over the whole layer, plain
    # areas included (single-colour tiles cannot be matched one by one).
    if v2:
        with open(os.path.join(hud, "pictures.txt"), "w") as fh:
            for name, anchors in pics.items():
                fh.write(f"{name} " + " ".join(f"{c},{r},{meta['tiles'][k]['p']}" for c, r, k in anchors) + "\n")
                print(f"  picture: {name} ({len(anchors)} anchors)")
    # Placed graphics (sprites.txt): each edited graphic is recognised at the spot it was
    # captured at and drawn cell by cell from its own painting, so repeated 8x8 blocks painted
    # differently and plain single-colour blocks come out exactly as painted. Cells whose
    # painting equals the shared tile reuse it; the rest get their own slice "<elem>_<r>_<c>".
    keep = set(edited)
    nslices = 0
    listed = placed_only | {tid for tid, v in shared_index.items() if v["original"] and not all(x == 1 for x in bytes.fromhex(v["original"]["p"]))}
    if v2:
        with open(os.path.join(hud, "sprites.txt"), "w") as fh:
            for name, (e, cells) in sprites.items():
                if not any(b for _, _, _, b, _ in cells):
                    continue
                fh.write(f"sprite {name} {e['x']} {e['y']} {len(cells)}\n")
                for r, c, tid, blk, T in cells:
                    o = meta["tiles"][tid]
                    if blk is None:
                        use = "-"                                    # unchanged: only used to recognise it
                    elif tid in listed and edited[tid][1] == blk:
                        use = tid
                    else:
                        use = f"{name[:4]}_{r}_{c}"
                        write_png(os.path.join(out_dir, use + ".png"), T, T, 4, blk)
                        keep.add(use); nslices += 1
                    fh.write(f"{c} {r} {use} {len(o['c'])} {o['p']} {''.join(o['c'])}\n")
                print(f"  placed graphic: {name}")
    # every tile the game has shown (shape + colours, FNV-1a 64), for the proxy's scroll detection
    import struct
    with open(os.path.join(hud, "known.bin"), "wb") as fh:
        for v in meta["tiles"].values():
            b = bytes.fromhex(v["p"]) + b"".join(bytes.fromhex(c) for c in v["c"])
            h = 1469598103934665603
            for x in b:
                h = ((h ^ x) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
            fh.write(struct.pack("<Q", h))
    # tiles no longer edited are removed, so reverting an element reverts the game
    for f in glob.glob(os.path.join(out_dir, "*.png")):
        if os.path.basename(f)[:-4] not in keep:
            os.remove(f)
    print(f"{len(edited)} edited tiles + {nslices} placed-graphic slices written to {out_dir}")
    loose = [x for x in conflicts if x[1] not in sprites or x[2] not in sprites]
    for tid, a, b in loose:
        print(f"  note: tile {tid} painted differently in {a} and {b}; where it appears elsewhere, {a}'s is used")


# ==================================================================================================
# Version 4 (hud_organise.py v4): fonts, graphics and instruments are "patterns" the proxy
# recognises anywhere on screen and draws cell by cell from your painting.
def _blocks(path, cols, rows):
    """{(c, r): RGBA block bytes} of a picture cut into cols x rows cells, and the cell size."""
    W, H, bpp, d = read_png(path)
    if W % cols or H % rows or W // cols != H // rows:
        return None, 0
    T = W // cols
    out = {}
    for r in range(rows):
        for c in range(cols):
            blk = bytearray(T * T * 4)
            for y in range(T):
                for x in range(T):
                    s = ((r * T + y) * W + c * T + x) * bpp
                    blk[(y * T + x) * 4:(y * T + x) * 4 + 4] = bytes(d[s:s + 4]) if bpp == 4 else bytes(d[s:s + 3]) + b"\xff"
            out[(c, r)] = bytes(blk)
    return out, T


def split4(hud, meta):
    out_dir = os.path.join(hud, "tiles")
    os.makedirs(out_dir, exist_ok=True)
    T_ = meta["tiles"]
    occ_path = os.path.join(hud, "occurrences.json")
    occ = json.load(open(occ_path)) if os.path.exists(occ_path) else {}
    rarity = {p: sum(len(v) for v in cs.values()) for p, cs in occ.items()}
    keep_files = set()

    def element_blocks(e):
        p = os.path.join(hud, "elements", e["name"] + ".png")
        po = os.path.join(hud, "elements_original", e["name"] + ".png")
        if not (os.path.exists(p) and os.path.exists(po)):
            return None
        rows, cols = len(e["layout"]), len(e["layout"][0])
        if open(p, "rb").read() == open(po, "rb").read():
            return None
        a, T = _blocks(p, cols, rows)
        if a is None:
            print(f"  {e['name']}: size is not an even multiple of {cols}x{rows} cells, skipped")
            return None
        b, To = _blocks(po, cols, rows)
        changed = {pos for pos in a if T != To or a[pos] != b[pos]}
        return a, T, changed

    # ---- 1. plain ROM font and countdown digits: shared tiles, as before ----------------------
    edited, index, conflicts = {}, {}, []
    for e in meta["elements"]:
        if e["kind"] != "tilefont":
            continue
        eb = element_blocks(e)
        if not eb:
            continue
        a, T, changed = eb
        for (c, r) in sorted(changed):
            tid = e["layout"][r][c]
            if not tid:
                continue
            if tid in edited:
                if edited[tid][1] != a[(c, r)]:
                    conflicts.append((tid, edited[tid][0], e["name"]))
                continue
            edited[tid] = (e["name"], a[(c, r)], T)
    flat = 0
    with open(os.path.join(hud, "tiles.txt"), "w") as fh:
        for tid, (src, blk, T) in edited.items():
            write_png(os.path.join(out_dir, tid + ".png"), T, T, 4, blk)
            keep_files.add(tid)
            o = T_[tid]
            index[tid] = dict(size=T, from_element=src, original=o)
            if all(x == 1 for x in bytes.fromhex(o["p"])):
                flat += 1
                continue
            fh.write(f"{tid} {T} {len(o['c'])} {o['p']} {''.join(o['c'])}\n")
    write_variants(hud, meta, index)
    print(f"  plain font / countdown digits: {len(edited)} painted tiles")

    # ---- 2. whole background pictures -------------------------------------------------------------
    npic = 0
    with open(os.path.join(hud, "pictures.txt"), "w") as fh:
        for e in meta["elements"]:
            if e["kind"] != "picture":
                continue
            p = os.path.join(hud, "elements", e["name"] + ".png")
            po = os.path.join(hud, "elements_original", e["name"] + ".png")
            if not (os.path.exists(p) and os.path.exists(po)) or open(p, "rb").read() == open(po, "rb").read():
                continue
            cand = [(c, r) for c, r in e.get("anchor_cells", []) if e["layout"][r][c]
                    and not all(x == 1 for x in bytes.fromhex(T_[e["layout"][r][c]]["p"]))]
            step = max(1, len(cand) // 24)
            anchors = cand[::step][:24]
            if len(anchors) < 8:
                print(f"  {e['name']}: too few distinctive cells to recognise it, skipped")
                continue
            fh.write(e["name"] + " " + " ".join(
                f"{c},{r},{T_[e['layout'][r][c]]['p']},{''.join(T_[e['layout'][r][c]]['c'])}" for c, r in anchors) + "\n")
            npic += 1
    print(f"  background pictures: {npic}")

    # ---- 3. patterns: font characters, graphics, instruments --------------------------------------
    slices = {}
    npat = nsl = 0
    small = []
    with open(os.path.join(hud, "patterns.txt"), "w") as fh:
        for e in meta["elements"]:
            if e["kind"] not in ("font", "graphic", "instrument"):
                continue
            eb = element_blocks(e)
            if not eb:
                continue
            a, T, changed = eb
            boxes = e.get("glyphs") or [[0, 0, len(e["layout"][0]), len(e["layout"])]]
            for gi, (bx, by, bw, bh) in enumerate(boxes):
                cells = [(x, y) for y in range(bh) for x in range(bw) if e["layout"][by + y][bx + x]]
                if not cells or not any((bx + x, by + y) in changed for x, y in cells):
                    continue
                detail = [q for q in cells if not all(v == 1 for v in bytes.fromhex(T_[e["layout"][by + q[1]][bx + q[0]]]["p"]))]
                if e["kind"] != "font" and len(detail) < 3:
                    small.append(e["name"]); continue          # too small to recognise on its own
                def info(x, y):
                    return T_[e["layout"][by + y][bx + x]]
                # anchors: the rarest non-flat cells, preferably with see-through pixels
                order = sorted(cells, key=lambda q: (all(v == 1 for v in bytes.fromhex(info(*q)["p"])),
                                                    all(v for v in bytes.fromhex(info(*q)["p"])),
                                                    rarity.get(info(*q)["p"], 0)))
                anchors = order[:2]
                rest = [q for q in cells if q not in anchors]
                # squares empty in the original that you painted into (art reaching past the
                # original outline): drawn where the screen is empty there
                extra = [(x, y) for y in range(bh) for x in range(bw) if not e["layout"][by + y][bx + x]
                         and (bx + x, by + y) in changed and any(a[(bx + x, by + y)][3::4])]
                kind = e["kind"]
                need = 100 if kind == "font" or len(cells) <= 6 else (60 if kind == "instrument" else 75)
                fh.write(f"pattern {e['name']}#{gi} {e.get('layer', 2)} {need} {len(cells) + len(extra)} {len(anchors)}\n")
                for x, y in anchors + rest:
                    o = info(x, y)
                    pos = (bx + x, by + y)
                    if pos in changed:
                        blk = a[pos]
                        h = hashlib.md5(blk + o["p"].encode() + "".join(o["c"]).encode()).hexdigest()[:15]
                        sid = "q" + h
                        if sid not in slices:
                            write_png(os.path.join(out_dir, sid + ".png"), T, T, 4, blk)
                            slices[sid] = 1; nsl += 1
                        keep_files.add(sid)
                    else:
                        sid = "-"
                    fh.write(f"{x} {y} {sid} {len(o['c'])} {o['p']} {''.join(o['c'])}\n")
                for x, y in extra:
                    blk = a[(bx + x, by + y)]
                    sid = "q" + hashlib.md5(blk + b"empty").hexdigest()[:15]
                    if sid not in slices:
                        write_png(os.path.join(out_dir, sid + ".png"), T, T, 4, blk)
                        slices[sid] = 1; nsl += 1
                    keep_files.add(sid)
                    fh.write(f"{x} {y} {sid} 0 {'00' * 64} -\n")
                npat += 1
    print(f"  patterns (characters / graphics with painting): {npat}, painted cells: {nsl}")
    if small:
        print(f"  left out (fewer than 3 detailed squares, would match anywhere): {', '.join(small)}")
    for f in glob.glob(os.path.join(out_dir, "*.png")):
        if os.path.basename(f)[:-4] not in keep_files:
            os.remove(f)
    for old in ("sprites.txt", "tiles.json"):
        if os.path.exists(os.path.join(hud, old)):
            os.remove(os.path.join(hud, old))
    for tid, a_, b_ in conflicts:
        print(f"  note: tile {tid} painted differently in {a_} and {b_}; {a_}'s is used")


if __name__ == "__main__":
    if len(sys.argv) >= 2 and sys.argv[1] == "export" and len(sys.argv) == 4:
        export(sys.argv[2], sys.argv[3])
    elif len(sys.argv) >= 2 and sys.argv[1] == "split" and len(sys.argv) == 3:
        split(sys.argv[2])
    else:
        print(__doc__)
