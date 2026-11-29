r"""Build SegaRally4KTexturePack for Wanszai's native port: d3d11.dll + settings + the 3D
texture pack (from a Texture Swapper export) + the HUD pack + README, as a folder and a zip.
Only reads its inputs.

usage: python -I make_release.py --textures <export .zip> --rips <TextureRips dir>
                                 --hud <HUD dir> --dll <d3d11.dll> --out <dir>
                                 [--version 0.9.7] [--author NAME] [--source URL]

What goes in (nothing of the game's own graphics):
  d3d11.dll, d3d11proxy.ini, "SegaRally4KTexturePack - README.txt"
  SegaRally4KTexturePack\scripts\srallyc.pat  from the export, unchanged
  SegaRally4KTexturePack\scripts\srallyc.fp   fingerprints of the originals (make_fingerprints.py)
  SegaRally4KTexturePack\scripts\<images>     every image srallyc.pat names
  SegaRally4KTexturePack\HUD\                 tiles\*.png (painted squares), elements\*.png
      (painted background pictures), tiles.txt / patterns.txt / pictures.txt with fingerprints
      of the original squares (hud_fingerprint.py), known.bin (hashes)
"""
import sys, os, shutil, hashlib, zipfile, argparse, subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hud_fingerprint

NAME = "SegaRally4KTexturePack"

INI = r"""; Settings for d3d11.dll (SegaRally4KTexturePack, Wanszai's native port).
; Lines starting with ; are comments. Changes take effect the next time you start the game.

[texture_pack]
; 3D textures: 1 = use the HD images, 0 = leave them as the game draws them
enabled=1
; pack folder: relative to the game folder, or a full path
pack_dir=SegaRally4KTexturePack
; these are relative to pack_dir (or full paths)
pat=scripts\srallyc.pat
images=scripts
fingerprints=scripts\srallyc.fp
originals=TextureRips
; largest image side in pixels (bigger images are scaled down when loaded); 1024 uses less GPU memory
max_size=2048
; brightness multiplier for colour images
brightness=1.0
; lighting for colour images on polygons with tinted colours (e.g. spectators)
default_light=0.91
; 1 = colour images follow the game's fades to white/black (experimental)
follow_fades=0
; image-loading threads
decode_threads=3

[hud]
; HUD and 2D graphics: 1 = use the HD artwork, 0 = leave them as the game draws them
enabled=1
; HUD folder: relative to the game folder, or a full path; empty = SegaRally4KTexturePack\HUD
dir=

[capture]
; Tools for pack makers - all off. When on, they save images of the game's textures and
; screen layers to a "texdump" folder next to the game.
home_key=0
auto_capture=0
layers=0

[cheats]
; Off (0). When any of these is not 0, d3d11.dll finds the game's work memory inside
; segarally.exe and changes it: timer=1 keeps the timer topped up, always_first=1 keeps you
; in 1st place, start_stage=1/2/3 starts on Forest/Mountain/Lakeside. With all of them 0
; it does nothing except re-read this file every 2 seconds.
present=1
timer=0
always_first=0
start_stage=0
"""

README = r"""SegaRally4KTexturePack {version} - for Wanszai's native PC port of Sega Rally Championship
{underline}

HD artwork for Sega Rally Championship (Sega, 1995) in Wanszai's native PC port
(segarally.exe). Made and tested with the port's version 1.0.0b.
  - 3D textures: {n_images} HD images (roads, scenery, cars, signs, sky ...)
  - HUD and 2D graphics: {n_hud} HD pieces (speedometer, timers, position, arrow signs,
    menus, title and stage pictures ...)
Artwork: {author}.
Not affiliated with or endorsed by Sega. None of the game's own graphics are included, and
no game files - you need the port.


Install
-------
1. Open the folder that contains segarally.exe.
2. Extract everything in this zip into that folder. d3d11.dll and d3d11proxy.ini must end up
   next to segarally.exe, with the SegaRally4KTexturePack folder beside them.
3. Start the game as usual.

Uninstall: delete d3d11.dll, d3d11proxy.ini, d3d11proxy.log, this README and the
SegaRally4KTexturePack folder. Nothing else is changed on your PC.

To switch the 3D textures or the HUD artwork off, set enabled=0 in the matching section of
d3d11proxy.ini.


What is in the zip
------------------
  d3d11.dll            the add-on that puts the artwork into the game (explained below)
  d3d11proxy.ini       its settings, with a comment on every line
  SegaRally4KTexturePack - README.txt   this file
  SegaRally4KTexturePack\scripts\
      srallyc.pat      which HD image replaces which original texture (the same format as
                       Model 2 Emulator texture packs)
      srallyc.fp       a fingerprint of each original texture - its size and a 64-bit hash of
                       its pixels - used to recognise it. Not the texture itself.
      *.png            the HD images
  SegaRally4KTexturePack\HUD\
      tiles\*.png, elements\*.png   the HD HUD artwork
      tiles.txt, patterns.txt, pictures.txt
                       which artwork goes where: for each original 8x8-pixel HUD square it
                       replaces, a fingerprint (64-bit hashes of its shape and outline) and
                       its colours. Not the original pixels.
      known.bin        hashes of every HUD square the game shows, used to work out where the
                       HUD grid sits when the screen scrolls


What d3d11.dll does - in full
-----------------------------
Windows looks for a program's DLLs in the program's own folder first. The game uses
Direct3D 11 (d3d11.dll) to draw, so it loads this d3d11.dll. This DLL then loads the real
d3d11.dll from the Windows system folder and passes every call on to it, so the game draws
as normal - except for these additions:

  3D textures   It keeps a copy of the game's texture sheet as the game updates it. When a
                texture's pixels match a fingerprint in srallyc.fp exactly, the HD image named
                in srallyc.pat is drawn instead. To do that it swaps the game's 3D pixel
                shader for its own (compiled at start-up with Windows' d3dcompiler_47.dll).
  HUD           It looks at the game's two 2D screen layers (HUD and backgrounds) as they are
                drawn, recognises the pieces listed in the HUD folder by their fingerprints,
                and draws the HD artwork over them. Anything it doesn't recognise is left as
                the game drew it. The first time it sees an original square on screen it
                keeps a copy of it in memory (never on disk) - that lets it handle the
                speedometer needle over the dial, digits changing in the gear box and text
                fading in and out.

  Reads:   d3d11proxy.ini, the SegaRally4KTexturePack folder.
  Writes:  d3d11proxy.log next to the game - a plain-text log of what it loaded and did,
           started fresh each time you play. If d3d11proxy.ini is missing it writes a new
           one with the default settings.
  Does not: connect to the internet, open any other files (apart from loading Windows' own
           d3d11.dll and d3dcompiler_47.dll), install anything, change the registry, or
           run anything outside segarally.exe.
  Optional, off by default (see d3d11proxy.ini): capture tools for pack makers, and cheats
           (which change the game's memory while it runs).

Source code: {source}
SHA-256 of d3d11.dll: {sha}


Troubleshooting
---------------
- Nothing changed in the game: check d3d11.dll is in the same folder as segarally.exe, then
  open d3d11proxy.log - it lists what was loaded ("replace: ..." for 3D textures, "hud: ..."
  for the HUD) and any file it could not read.
- Out of GPU memory / stutter on weak graphics cards: set max_size=1024 in d3d11proxy.ini.
"""


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--textures", required=True, help="Texture Swapper export zip")
    ap.add_argument("--rips", required=True, help="TextureRips folder (only read, for fingerprints)")
    ap.add_argument("--hud", required=True); ap.add_argument("--dll", required=True); ap.add_argument("--out", required=True)
    ap.add_argument("--version", default="0.9.7")
    ap.add_argument("--author", default="(author name)")
    ap.add_argument("--source", default="(link added when the source code is published)")
    a = ap.parse_args()

    name = f"{NAME}-{a.version}-WanszaiPort"
    root = os.path.join(a.out, name)
    if os.path.exists(root):
        shutil.rmtree(root)                       # our own output folder from an earlier build
    sc_out = os.path.join(root, NAME, "scripts")
    hud_out = os.path.join(root, NAME, "HUD")
    os.makedirs(sc_out); os.makedirs(hud_out)

    # ---- 3D textures, from the export zip ----
    z = zipfile.ZipFile(a.textures)
    names = {n.split("/")[-1].lower(): n for n in z.namelist() if "/scripts/" in n and not n.endswith("/")}
    pat = os.path.join(sc_out, "srallyc.pat")
    with open(pat, "wb") as fh:
        fh.write(z.read(names["srallyc.pat"]))
    images, missing = set(), []
    for ln in open(pat, encoding="latin-1"):
        p = ln.strip().split(None, 3)
        if len(p) < 4 or p[0].startswith("//"):
            continue
        f = p[3].strip()
        if f in images:
            continue
        if f.lower() in names:
            images.add(f)
            with open(os.path.join(sc_out, f), "wb") as fh:
                fh.write(z.read(names[f.lower()]))
        else:
            missing.append(f)
    subprocess.run([sys.executable, "-I", os.path.join(HERE, "make_fingerprints.py"), pat, a.rips,
                    os.path.join(sc_out, "srallyc.fp")], check=True)

    # ---- HUD: fingerprints instead of the original squares, painted art, hashes ----
    n_sq = hud_fingerprint.convert(a.hud, hud_out)
    if os.path.exists(os.path.join(a.hud, "known.bin")):
        shutil.copy2(os.path.join(a.hud, "known.bin"), hud_out)
    tiles = set()
    for f in ("tiles.txt", "patterns.txt"):
        p = os.path.join(a.hud, f)
        if not os.path.exists(p):
            continue
        for ln in open(p):
            t = ln.split()
            if not t:
                continue
            if f == "tiles.txt" and t[0] != "=":
                tiles.add(t[0])
            elif f == "patterns.txt" and t[0] != "pattern" and len(t) >= 3 and t[2] != "-":
                tiles.add(t[2])
    os.makedirs(os.path.join(hud_out, "tiles"))
    lost = []
    for t in sorted(tiles):
        src = os.path.join(a.hud, "tiles", t + ".png")
        if os.path.exists(src):
            shutil.copy2(src, os.path.join(hud_out, "tiles"))
        else:
            lost.append(t)
    pics = []
    p = os.path.join(a.hud, "pictures.txt")
    if os.path.exists(p):
        os.makedirs(os.path.join(hud_out, "elements"))
        for ln in open(p):
            t = ln.split()
            if t:
                pics.append(t[0])
                shutil.copy2(os.path.join(a.hud, "elements", t[0] + ".png"), os.path.join(hud_out, "elements"))
    n_pat = sum(1 for ln in open(os.path.join(a.hud, "patterns.txt")) if ln.startswith("pattern ")) \
        if os.path.exists(os.path.join(a.hud, "patterns.txt")) else 0

    # ---- dll, ini, readme ----
    shutil.copy2(a.dll, os.path.join(root, "d3d11.dll"))
    with open(os.path.join(root, "d3d11proxy.ini"), "w", newline="\r\n") as fh:
        fh.write(INI)
    title = f"{NAME} {a.version} - for Wanszai's native PC port of Sega Rally Championship"
    with open(os.path.join(root, f"{NAME} - README.txt"), "w", newline="\r\n", encoding="utf-8") as fh:
        fh.write(README.format(version=a.version, underline="=" * len(title), n_images=len(images),
                               n_hud=n_pat + len(pics), author=a.author, source=a.source,
                               sha=sha256(os.path.join(root, "d3d11.dll"))))

    # ---- zip (PNGs stored, they are already compressed) ----
    zpath = os.path.join(a.out, name + ".zip")
    if os.path.exists(zpath):
        os.remove(zpath)
    with zipfile.ZipFile(zpath, "w") as zo:
        for d, _, files in os.walk(root):
            for f in sorted(files):
                full = os.path.join(d, f)
                zo.write(full, os.path.relpath(full, root),
                         zipfile.ZIP_STORED if f.lower().endswith(".png") else zipfile.ZIP_DEFLATED)
    print(f"{name}: {len(images)} 3D images, HUD: {n_pat} patterns + {len(pics)} pictures, "
          f"{len(tiles)} HD tiles, {n_sq} original squares as fingerprints")
    if missing:
        print(f"  images named in srallyc.pat but not in the export (left out): {', '.join(missing)}")
    if lost:
        print(f"  HUD tiles listed but not found: {len(lost)}")
    print(f"  folder: {root}\n  zip:    {zpath} ({os.path.getsize(zpath) / 1048576:.0f} MB)")


if __name__ == "__main__":
    main()
