r"""SegaRally4KTexturePack release tool.

Point it at a Texture Swapper export (SRC_4K_Texpack_x.y.z.zip). It builds
  SegaRally4KTexturePack-x.y.z-WanszaiPort.zip            3D textures + HUD + d3d11.dll
  SegaRally4KTexturePack-x.y.z-Model2Emulator-Port0r.zip  the export + an install README
and publishes a GitHub release vx.y.z with those two and the export itself, unchanged.

GitHub sign-in uses the GitHub CLI (gh): "Sign in" opens a window where gh shows a one-time
code and opens github.com in your browser to approve it. This tool never sees your password.

Run without arguments for the window. Command line (no window):
  python release_tool.py --export <zip> --hud <HUD dir> --rips <TextureRips dir>
                         [--out <dir>] [--repo owner/name] [--publish] [--yes]
"""
import sys, os, re, json, glob, queue, shutil, hashlib, zipfile, argparse, threading, subprocess, webbrowser

TOOLS = os.path.dirname(os.path.abspath(__file__))
REPO_DIR = os.path.dirname(TOOLS)
SRC = os.path.join(REPO_DIR, "src")
SETTINGS = os.path.join(TOOLS, "release_tool_settings.json")      # local only (.gitignore)
NAME = "SegaRally4KTexturePack"
AUTHOR = "ScottMadeAThing"
DEFAULT_REPO = "in4ri/SegaRally4KTexturePack"
EXPORT_RE = re.compile(r"^SRC_4K_Texpack_(\d+)\.(\d+)\.(\d+)\.zip$", re.I)
NO_WINDOW = 0x08000000 if os.name == "nt" else 0

M2_README = """SegaRally4KTexturePack {version} - 3D textures for Model 2 Emulator and Port0r
{underline}

HD 3D textures for Sega Rally Championship (Sega, 1995), by {author}.
This is the Texture Swapper export of the pack, with this README added.
Not affiliated with or endorsed by Sega. No game files are included.

Model 2 Emulator: copy everything inside "Sega Rally Championship\\scripts" into the
  emulator's "scripts" folder (replace the files when asked).
Port0r: put this zip, as it is, into Port0r's "hd" folder.

What is inside "scripts":
  srallyc.pat, srallycb.pat   which HD image replaces which original texture
  *.png                       the HD images
  mode_*.ps, *.lua, model2lua.txt
                              the Model 2 Emulator's own texture-replacement shaders, scripts
                              and format notes, as the Texture Swapper exports them
"Texture Pack Changelog.txt" lists what changed in each version.

HUD / 2D graphics: these emulators have no way to replace them. The HUD is in the
WanszaiPort download, for Wanszai's native PC port.

More, source code and other downloads: https://github.com/{repo}
Artwork licence: CC BY-NC 4.0 (https://creativecommons.org/licenses/by-nc/4.0/) - share and
adapt with credit to {author}, not for sale.
"""

NOTES = """HD 3D textures and HUD for **Sega Rally Championship**, by {author}.

### Downloads
| File | For |
|---|---|
| `{wz}` | **Wanszai's native PC port**: 3D textures + HUD + `d3d11.dll`. Extract into the folder with `segarally.exe`. |
| `{m2}` | **Model 2 Emulator / Port0r**: 3D textures. Model 2 Emulator: copy the `scripts` contents into the emulator's `scripts` folder. Port0r: put the zip in its `hd` folder. |
| `{raw}` | The Texture Swapper export exactly as made, for updating by hand. |

What `d3d11.dll` does is explained in full in the README inside the WanszaiPort zip and in
the [repository README](https://github.com/{repo}#what-d3d11dll-does). Tested with Wanszai's
port 1.0.0b. "Texture Pack Changelog.txt" in each zip lists the texture changes.

### SHA-256
| File | SHA-256 |
|---|---|
{sums}
"""


# ------------------------------------------------------------------------------------ helpers
def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def version_of(path):
    m = EXPORT_RE.match(os.path.basename(path))
    return ".".join(m.groups()) if m else ""


def latest_export(folder):
    best = None
    for p in glob.glob(os.path.join(folder, "SRC_4K_Texpack_*.zip")):
        m = EXPORT_RE.match(os.path.basename(p))
        if m:
            v = tuple(int(x) for x in m.groups())
            if not best or v > best[0]:
                best = (v, p)
    return best[1] if best else ""


def run(cmd, log, cwd=None, check=True):
    log("> " + " ".join(f'"{c}"' if " " in c else c for c in cmd))
    p = subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, encoding="utf-8", errors="replace", creationflags=NO_WINDOW)
    out = []
    for ln in p.stdout:
        ln = ln.rstrip()
        out.append(ln)
        if ln:
            log("  " + ln)
    rc = p.wait()
    if check and rc:
        raise RuntimeError(f"failed (exit code {rc}): {' '.join(cmd[:3])}")
    return rc, "\n".join(out)


def gh():
    g = shutil.which("gh")
    if not g:
        for c in (r"C:\Program Files\GitHub CLI\gh.exe", r"C:\Program Files (x86)\GitHub CLI\gh.exe"):
            if os.path.exists(c):
                return c
    return g


def gh_login_name():
    g = gh()
    if not g:
        return None
    try:
        r = subprocess.run([g, "api", "user", "--jq", ".login"], capture_output=True, text=True,
                           timeout=20, creationflags=NO_WINDOW)
        return r.stdout.strip() if r.returncode == 0 and r.stdout.strip() else None
    except Exception:
        return None


def gh_sign_in():
    """A console window where gh asks for the sign-in (one-time code + browser)."""
    g = gh()
    if not g:
        webbrowser.open("https://cli.github.com/")
        return False
    subprocess.Popen(["cmd", "/c", "start", "GitHub sign-in", "cmd", "/k",
                      f'"{g}" auth login --hostname github.com --git-protocol https --web '
                      f'&& echo. && echo Signed in - you can close this window.'])
    return True


# ------------------------------------------------------------------------------------ build
def ensure_dll(log):
    dll = os.path.join(SRC, "build", "d3d11.dll")
    srcs = [os.path.join(SRC, f) for f in os.listdir(SRC) if os.path.isfile(os.path.join(SRC, f))]
    if os.path.exists(dll) and os.path.getmtime(dll) >= max(os.path.getmtime(f) for f in srcs):
        log(f"d3d11.dll is up to date ({dll})")
        return dll
    log("building d3d11.dll from src ...")
    run(["cmd", "/c", os.path.join(SRC, "build.bat")], log, cwd=SRC)
    if not os.path.exists(dll):
        raise RuntimeError("d3d11.dll was not built (Visual Studio Build Tools needed - see README)")
    return dll


def build_m2(export, out, version, repo, log):
    name = f"{NAME}-{version}-Model2Emulator-Port0r.zip"
    dst = os.path.join(out, name)
    tmp = dst + ".part"
    with zipfile.ZipFile(export) as zi, zipfile.ZipFile(tmp, "w") as zo:
        top = next((n.split("/")[0] for n in zi.namelist() if "/" in n), "Sega Rally Championship")
        for info in zi.infolist():
            zo.writestr(info, zi.read(info.filename),
                        zipfile.ZIP_STORED if info.filename.lower().endswith(".png") else zipfile.ZIP_DEFLATED)
        title = f"{NAME} {version} - 3D textures for Model 2 Emulator and Port0r"
        txt = M2_README.format(version=version, underline="=" * len(title), author=AUTHOR, repo=repo)
        zo.writestr(f"{top}/{NAME} - README.txt", txt.replace("\n", "\r\n"), zipfile.ZIP_DEFLATED)
    os.replace(tmp, dst)
    log(f"made {name} ({os.path.getsize(dst) / 1048576:.0f} MB)")
    return dst


def build_all(o, log):
    for k, what in (("export", "the export zip"), ("hud", "the HUD folder"), ("rips", "the TextureRips folder")):
        if not o[k] or not os.path.exists(o[k]):
            raise RuntimeError(f"choose {what} first")
    version = o["version"] or version_of(o["export"])
    if not re.match(r"^\d+\.\d+\.\d+$", version):
        raise RuntimeError("version must look like 0.9.7 (taken from the export's file name)")
    os.makedirs(o["out"], exist_ok=True)
    dll = ensure_dll(log)
    log(f"building the Wanszai's port version {version} ...")
    run([sys.executable, "-I", os.path.join(TOOLS, "make_release.py"), "--textures", o["export"],
         "--rips", o["rips"], "--hud", o["hud"], "--dll", dll, "--out", o["out"], "--version", version,
         "--author", AUTHOR, "--source", f"https://github.com/{o['repo']}"], log)
    wz = os.path.join(o["out"], f"{NAME}-{version}-WanszaiPort.zip")
    m2 = build_m2(o["export"], o["out"], version, o["repo"], log)
    return version, [wz, m2, o["export"]], dll


def publish(o, version, files, dll, log, confirm):
    g = gh()
    if not g:
        raise RuntimeError("GitHub CLI (gh) is not installed - https://cli.github.com/")
    who = gh_login_name()
    if not who:
        raise RuntimeError("not signed in to GitHub - use 'Sign in' first")
    log(f"signed in to GitHub as {who}")
    tag = f"v{version}"
    rows = [f"| `d3d11.dll` (in the WanszaiPort zip) | `{sha256(dll)}` |"]
    rows += [f"| `{os.path.basename(f)}` | `{sha256(f)}` |" for f in files]
    notes = NOTES.format(author=AUTHOR, repo=o["repo"], wz=os.path.basename(files[0]),
                         m2=os.path.basename(files[1]), raw=os.path.basename(files[2]), sums="\n".join(rows))
    nf = os.path.join(o["out"], f"release-notes-{version}.md")
    open(nf, "w", encoding="utf-8").write(notes)
    exists = run([g, "release", "view", tag, "--repo", o["repo"]], lambda s: None, check=False)[0] == 0
    if exists:
        if not confirm(f"Release {tag} already exists on {o['repo']}.\n\nReplace its downloads and notes "
                       f"with the ones just built?"):
            log("not published (release already exists)")
            return None
        log(f"uploading to the existing release {tag} (this can take a while) ...")
        run([g, "release", "upload", tag, *files, "--clobber", "--repo", o["repo"]], log)
        run([g, "release", "edit", tag, "--notes-file", nf, "--repo", o["repo"]], log)
    else:
        if not confirm(f"Publish {tag} on {o['repo']} (public) with:\n\n" +
                       "\n".join(os.path.basename(f) for f in files) + "\n\nUploading can take a while."):
            log("not published")
            return None
        log(f"creating release {tag} and uploading (this can take a while) ...")
        run([g, "release", "create", tag, *files, "--repo", o["repo"], "--title", f"{NAME} {version}",
             "--notes-file", nf], log)
    url = f"https://github.com/{o['repo']}/releases/tag/{tag}"
    log(f"published: {url}")
    return url


# ------------------------------------------------------------------------------------ settings
def load_settings():
    try:
        return json.load(open(SETTINGS, encoding="utf-8"))
    except Exception:
        return {}


def save_settings(o):
    try:
        json.dump({k: o[k] for k in ("hud", "rips", "out", "repo", "export_dir")}, open(SETTINGS, "w", encoding="utf-8"), indent=1)
    except Exception:
        pass


# ------------------------------------------------------------------------------------ window
def gui():
    import tkinter as tk
    from tkinter import ttk, filedialog, messagebox
    from tkinter.scrolledtext import ScrolledText

    s = load_settings()
    downloads = os.path.join(os.path.expanduser("~"), "Downloads")
    export_dir = s.get("export_dir") or downloads
    root = tk.Tk()
    root.title(f"{NAME} - release tool")
    root.minsize(760, 560)
    v = {k: tk.StringVar(value=val) for k, val in {
        "export": latest_export(export_dir), "version": "", "hud": s.get("hud", ""), "rips": s.get("rips", ""),
        "out": s.get("out", os.path.join(REPO_DIR, "dist")), "repo": s.get("repo", DEFAULT_REPO)}.items()}
    v["version"].set(version_of(v["export"].get()))
    v["export"].trace_add("write", lambda *a: v["version"].set(version_of(v["export"].get())))
    gh_state = tk.StringVar(value="checking GitHub sign-in ...")
    q = queue.Queue()
    busy = {"on": False}

    frm = ttk.Frame(root, padding=12); frm.pack(fill="both", expand=True)
    frm.columnconfigure(1, weight=1)

    def row(r, label, key, pick):
        ttk.Label(frm, text=label).grid(row=r, column=0, sticky="w", pady=3)
        ttk.Entry(frm, textvariable=v[key]).grid(row=r, column=1, sticky="ew", padx=6)
        if pick:
            ttk.Button(frm, text="Browse...", command=pick).grid(row=r, column=2)

    def pick_export():
        p = filedialog.askopenfilename(title="Texture Swapper export", initialdir=os.path.dirname(v["export"].get()) or downloads,
                                       filetypes=[("Texture Swapper export", "SRC_4K_Texpack_*.zip"), ("zip", "*.zip")])
        if p: v["export"].set(os.path.normpath(p))

    def pick_dir(key, title):
        p = filedialog.askdirectory(title=title, initialdir=v[key].get() or None)
        if p: v[key].set(os.path.normpath(p))

    row(0, "Texture Swapper export (.zip)", "export", pick_export)
    row(1, "Version", "version", None)
    row(2, "HUD folder", "hud", lambda: pick_dir("hud", "HUD folder (with tiles.txt / patterns.txt)"))
    row(3, "TextureRips folder", "rips", lambda: pick_dir("rips", "TextureRips folder (original dumps, only read)"))
    row(4, "Output folder", "out", lambda: pick_dir("out", "Where the zips are written"))
    row(5, "GitHub repository", "repo", None)

    ghf = ttk.Frame(frm); ghf.grid(row=6, column=0, columnspan=3, sticky="ew", pady=(10, 4))
    ttk.Label(ghf, textvariable=gh_state).pack(side="left")
    ttk.Button(ghf, text="Check again", command=lambda: check_gh()).pack(side="right")
    ttk.Button(ghf, text="Sign in to GitHub...", command=lambda: (gh_sign_in(), gh_state.set(
        "finish signing in in the window that opened, then press Check again"))).pack(side="right", padx=6)

    btns = ttk.Frame(frm); btns.grid(row=7, column=0, columnspan=3, sticky="ew", pady=6)
    b_build = ttk.Button(btns, text="Build only", command=lambda: start(False))
    b_pub = ttk.Button(btns, text="Build and publish", command=lambda: start(True))
    b_build.pack(side="left"); b_pub.pack(side="left", padx=6)
    ttk.Button(btns, text="Open releases page",
               command=lambda: webbrowser.open(f"https://github.com/{v['repo'].get()}/releases")).pack(side="right")
    ttk.Button(btns, text="Open output folder",
               command=lambda: os.startfile(v["out"].get()) if os.path.isdir(v["out"].get()) else None).pack(side="right", padx=6)

    logw = ScrolledText(frm, height=18, font=("Consolas", 9)); logw.grid(row=8, column=0, columnspan=3, sticky="nsew")
    frm.rowconfigure(8, weight=1)

    def log(msg): q.put(("log", msg))

    def pump():
        try:
            while True:
                kind, val = q.get_nowait()
                if kind == "log":
                    logw.insert("end", val + "\n"); logw.see("end")
                elif kind == "gh":
                    gh_state.set(val)
                elif kind == "done":
                    busy["on"] = False
                    b_build.state(["!disabled"]); b_pub.state(["!disabled"])
                    if val:
                        messagebox.showinfo(NAME, val)
                elif kind == "ask":
                    text, box = val
                    box.append(messagebox.askyesno(NAME, text)); box_event.set()
        except queue.Empty:
            pass
        root.after(100, pump)

    box_event = threading.Event()

    def confirm(text):                                   # called from the worker thread
        box = []; box_event.clear(); q.put(("ask", (text, box))); box_event.wait()
        return box[0]

    def check_gh():
        def w():
            if not gh():
                q.put(("gh", "GitHub CLI (gh) is not installed - 'Sign in' opens its download page"))
                return
            who = gh_login_name()
            q.put(("gh", f"GitHub: signed in as {who}" if who else "GitHub: not signed in"))
        threading.Thread(target=w, daemon=True).start()

    def start(do_publish):
        if busy["on"]:
            return
        o = {k: v[k].get().strip() for k in v}
        o["export_dir"] = os.path.dirname(o["export"])
        save_settings(o)
        busy["on"] = True
        b_build.state(["disabled"]); b_pub.state(["disabled"])

        def w():
            msg = None
            try:
                version, files, dll = build_all(o, log)
                log("built:\n  " + "\n  ".join(files))
                if do_publish:
                    url = publish(o, version, files, dll, log, confirm)
                    msg = f"Published {NAME} {version}:\n{url}" if url else None
                else:
                    msg = f"Built {NAME} {version} in\n{o['out']}"
            except Exception as e:
                log(f"ERROR: {e}")
                msg = f"Stopped: {e}"
            q.put(("done", msg))
        threading.Thread(target=w, daemon=True).start()

    check_gh()
    log(f"{NAME} release tool. Steps: pick the export (the newest one in {export_dir} is chosen), "
        f"sign in to GitHub if needed, then 'Build and publish'.")
    root.after(100, pump)
    root.mainloop()


def main():
    if len(sys.argv) == 1:
        gui(); return
    ap = argparse.ArgumentParser(description="SegaRally4KTexturePack release tool")
    ap.add_argument("--export", required=True); ap.add_argument("--hud", required=True); ap.add_argument("--rips", required=True)
    ap.add_argument("--out", default=os.path.join(REPO_DIR, "dist")); ap.add_argument("--repo", default=DEFAULT_REPO)
    ap.add_argument("--version", default=""); ap.add_argument("--publish", action="store_true")
    ap.add_argument("--yes", action="store_true", help="don't ask before publishing")
    a = ap.parse_args()
    o = dict(export=a.export, hud=a.hud, rips=a.rips, out=a.out, repo=a.repo, version=a.version,
             export_dir=os.path.dirname(a.export))
    log = lambda m: print(m, flush=True)
    version, files, dll = build_all(o, log)
    if a.publish:
        publish(o, version, files, dll, log, lambda t: a.yes or input(t + " [y/N] ").lower().startswith("y"))


if __name__ == "__main__":
    main()
