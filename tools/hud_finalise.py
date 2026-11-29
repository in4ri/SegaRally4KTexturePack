r"""Wrap up the HUD set: keep only the pictures you painted, move the rest out of the way.

usage: python -I hud_finalise.py <HUD dir> [<archive dir>] [--dry-run]

Keeps every picture in elements\ that differs from its untouched copy in elements_original\
(plus pictures you put in elements\ yourself), with its original - the split needs both to see
what you changed. Every unpainted picture and its original are MOVED - nothing is deleted - to
the archive folder (default: HUD_unused next to the HUD folder), with a copy of the full
layout.json; layout.json in the HUD folder is trimmed to the kept pictures. occurrences.json
(colour variants of your painted fonts) and known.bin (the proxy's scroll detection) stay.
Run the split afterwards; its output is the same as before, because unpainted pictures never
produce a replacement.

To work on an archived picture later: move it and its original back into elements\ and
elements_original\, and its entry from the archived layout_full_*.json back into layout.json.

Pictures saved while this runs are kept.
"""
import sys, os, glob, json, time, shutil

def main():
    if len(sys.argv) < 2:
        print(__doc__); return
    hud = sys.argv[1]
    dry = "--dry-run" in sys.argv[2:]
    rest = [a for a in sys.argv[2:] if a != "--dry-run"]
    arch = rest[0] if rest else os.path.join(os.path.dirname(os.path.abspath(hud)), "HUD_unused")
    t0 = time.time()
    el, org = os.path.join(hud, "elements"), os.path.join(hud, "elements_original")
    lay_path = os.path.join(hud, "layout.json")
    meta = json.load(open(lay_path))
    names = {e["name"] for e in meta["elements"]}

    def painted(n):
        p, po = os.path.join(el, n + ".png"), os.path.join(org, n + ".png")
        if not os.path.exists(p):
            return False
        if not os.path.exists(po):
            return True                               # no original to compare with: yours, keep
        return open(p, "rb").read() != open(po, "rb").read()

    keep, drop = [], []
    for e in meta["elements"]:
        (keep if painted(e["name"]) else drop).append(e["name"])
    own = sorted(os.path.basename(f)[:-4] for f in glob.glob(os.path.join(el, "*.png"))
                 if os.path.basename(f)[:-4] not in names)
    kinds = {}
    for n in keep:
        kinds[n[0]] = kinds.get(n[0], 0) + 1
    print(f"painted pictures kept: {len(keep)} " + str(dict(sorted(kinds.items()))))
    if own:
        print(f"pictures not in the set, kept as they are: {', '.join(own)}")
    print(f"unpainted pictures to move to {arch}: {len(drop)}")
    if dry:
        print("(dry run - nothing changed)"); return

    def move(f, sub):
        d = os.path.join(arch, sub)
        os.makedirs(d, exist_ok=True)
        dst = os.path.join(d, os.path.basename(f))
        k = 2
        while os.path.exists(dst):                    # never overwrite something archived earlier
            dst = os.path.join(d, os.path.basename(f)[:-4] + f"_{k}.png"); k += 1
        shutil.move(f, dst)

    def saved_meanwhile(f):
        return os.path.exists(f) and os.path.getmtime(f) > t0
    os.makedirs(arch, exist_ok=True)
    shutil.copy2(lay_path, os.path.join(arch, "layout_full_" + time.strftime("%Y%m%d-%H%M") + ".json"))
    kept_late = []
    for n in drop:
        p, po = os.path.join(el, n + ".png"), os.path.join(org, n + ".png")
        if saved_meanwhile(p):
            kept_late.append(n); continue
        if os.path.exists(p):
            move(p, "elements")
        if os.path.exists(po):
            move(po, "elements_original")
    keep_set = set(keep) | set(kept_late)
    # originals with no picture left (e.g. from earlier runs)
    for f in glob.glob(os.path.join(org, "*.png")):
        n = os.path.basename(f)[:-4]
        if n not in keep_set and n not in own and not os.path.exists(os.path.join(el, n + ".png")):
            move(f, "elements_original")
    elements = [e for e in meta["elements"] if e["name"] in keep_set]
    used = {k for e in elements for row in e["layout"] for k in row if k}
    meta["elements"] = elements
    meta["tiles"] = {k: v for k, v in meta["tiles"].items() if k in used}
    tmp = lay_path + ".tmp"
    json.dump(meta, open(tmp, "w"))
    os.replace(tmp, lay_path)
    if kept_late:
        print(f"saved by you while this ran, kept: {', '.join(kept_late)}")
    print(f"done: {len(elements)} pictures left in elements\\, the rest is in {arch} - now run the split")

if __name__ == "__main__":
    main()
