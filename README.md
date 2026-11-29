# SegaRally4KTexturePack

HD artwork for **Sega Rally Championship** (Sega, 1995, Model 2 arcade): new 3D textures
(roads, scenery, cars, signs, sky) and a fully repainted HUD and 2D graphics
(speedometer, timers, position, arrow signs, menus, title and stage pictures).

Artwork by **ScottMadeAThing**. Not affiliated with or endorsed by Sega. None of the game's
own graphics are included, and no game files: you need the game and an emulator or port.

## Downloads

Get them from [Releases](../../releases).

| Download | For | Contains |
|---|---|---|
| `SegaRally4KTexturePack-<version>-WanszaiPort.zip` | Wanszai's native PC port (`segarally.exe`) | 3D textures **and** HUD, plus `d3d11.dll`, the add-on that puts them into the game |
| `SegaRally4KTexturePack-<version>-Model2Emulator-Port0r.zip` | Model 2 Emulator, Port0r | 3D textures only (the standard `.pat` texture-pack format these use), with an install README |
| `SRC_4K_Texpack_<version>.zip` | updating by hand | the Texture Swapper export exactly as made |

### What works where

| | 3D textures | HUD / 2D graphics |
|---|---|---|
| Wanszai's native port (tested with 1.0.0b) | yes | yes |
| Model 2 Emulator | yes - the pack is made and checked in it, in its `.pat` format | no - the emulator has no way to replace 2D graphics |
| Port0r | yes - it loads `.pat` packs (earlier versions of this pack were used with it; this version not tested there yet) | no - no way to replace 2D graphics |

## Install

**Wanszai's native port:** extract the zip into the folder that contains `segarally.exe`,
so that `d3d11.dll`, `d3d11proxy.ini` and the `SegaRally4KTexturePack` folder sit next to
it. Start the game as usual. To uninstall, delete `d3d11.dll`, `d3d11proxy.ini`,
`d3d11proxy.log`, the README and the `SegaRally4KTexturePack` folder.

**Model 2 Emulator:** extract the zip and copy the contents of its `scripts` folder into the
emulator's `scripts` folder. Besides the HD images and `srallyc.pat` / `srallycb.pat`, it
holds the emulator's own texture-replacement files (`mode_*.ps`, `*.lua`, `model2lua.txt`)
as exported by the Texture Swapper.

**Port0r:** put the zip in Port0r's `hd` folder.

## What `d3d11.dll` does

It is in full in the README inside the download; in short:

- Windows loads a program's DLLs from the program's own folder first, so the game loads
  this `d3d11.dll`. It loads the real Windows `d3d11.dll` and passes every call on to it.
- **3D textures:** it keeps a copy of the game's texture sheet. When a texture's pixels
  exactly match a fingerprint in `srallyc.fp` (its size and a 64-bit hash of its pixels),
  it draws the HD image instead, using its own pixel shader.
- **HUD:** it recognises the original 8x8-pixel HUD squares on the game's 2D layers by
  their fingerprints (hashes of shape and outline, plus colours) and draws the HD artwork
  over them. The first time it sees an original square it keeps a copy in memory (never on
  disk) for the speedometer needle, gear-box digits and fades.
- It reads only `d3d11proxy.ini` and the pack folder and writes only `d3d11proxy.log`. No
  internet, no other files, no registry, nothing installed.
- Optional and off by default: capture tools for pack makers, and cheats (which change the
  game's memory). See `d3d11proxy.ini`.

The release notes list the SHA-256 checksum of each `d3d11.dll`.

## Building from source

Requirements: Windows, Visual Studio Build Tools (MSVC x64; `src\build.bat` expects the
2026 Build Tools path - adjust the `vcvars64.bat` line for other versions) and Python 3.

```
cd src
build.bat
```

The DLL is written to `src\build\d3d11.dll`.

## Making the pack (tools)

| Tool | What it does |
|---|---|
| `tools/hud_organise.py` | Builds the HUD editing set (one picture per graphic, fonts, backgrounds) from layer captures |
| `tools/hud_tiles.py split` | Turns painted pictures into what the DLL reads (`tiles.txt`, `patterns.txt`, `pictures.txt`, HD tiles) |
| `tools/hud_finalise.py` | Moves every unpainted picture out of the editing set (nothing is deleted) |
| `tools/make_fingerprints.py` | Writes `srallyc.fp`: a fingerprint of each original 3D texture |
| `tools/hud_fingerprint.py` | Rewrites the HUD files with fingerprints instead of the original squares |
| `tools/make_release.py` | Builds the Wanszai-port download from a Texture Swapper export and the HUD folder |
| `tools/release_tool.py` (`Release tool.bat`) | A window for new versions: pick the newest `SRC_4K_Texpack_x.y.z.zip`, sign in to GitHub (through the GitHub CLI, in your browser), then *Build and publish* - it makes the WanszaiPort and Model2Emulator-Port0r zips and publishes release `vx.y.z` with those two and the export itself |

### Publishing a new version

1. Export the pack from the Texture Swapper (`SRC_4K_Texpack_x.y.z.zip`).
2. Double-click `Release tool.bat`. The newest export in Downloads is already chosen and the
   version is read from its name.
3. If it says *not signed in*, press **Sign in to GitHub...**: a window opens where the GitHub
   CLI shows a one-time code and opens github.com in your browser to approve it. Then press
   **Check again**.
4. Press **Build and publish** and confirm. Uploading takes a few minutes.

If the HUD artwork changed, run `tools/hud_tiles.py split` on the HUD folder first.
The tool needs Python 3, the [GitHub CLI](https://cli.github.com/), and Visual Studio Build
Tools when `src` has changed (it rebuilds `d3d11.dll`).

## Credits

- Artwork: ScottMadeAThing
- Wanszai, for the native PC port this add-on works with
- ElSemi's Model 2 Emulator, whose `.pat` texture-pack format the 3D textures use

## Licence

- Source code (`src/`, `tools/`): MIT, see [LICENSE](LICENSE).
- Artwork in the release downloads: Creative Commons Attribution-NonCommercial 4.0
  (CC BY-NC 4.0), see [LICENSE-ARTWORK.md](LICENSE-ARTWORK.md).

Sega Rally Championship is a trademark of Sega. This project is a fan work.
