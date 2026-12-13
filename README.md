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
| `SegaRally4KTexturePack-<version>-WanszaiPort.zip` | Wanszai's PC ports (`segarally.exe` and `srally_pc.exe`) | 3D textures **and** HUD, plus `d3d11.dll`, the add-on that puts them into the game |
| `SegaRally4KTexturePack-<version>-Model2Emulator-Port0r.zip` | Model 2 Emulator, Port0r | 3D textures only (the standard `.pat` texture-pack format these use), with an install README |

### What works where

| | 3D textures | HUD / 2D graphics |
|---|---|---|
| Wanszai's native port `segarally.exe` (tested with 1.0.0b / 1.0.0c) | yes | yes |
| Wanszai's decompiled port `srally_pc.exe` | yes, including the port's own Sega Rally 2 Stratos and Lakeside course-select card (IDs starting `F0`) | yes - the same HUD folder (tested on the race HUD, title, rankings and attract screens; the labels TOTAL TIME / POSITION / BEST TIME and the best-times table stay original, as no HD art matches them yet) |
| Model 2 Emulator | yes - the pack is made and checked in it, in its `.pat` format | no - the emulator has no way to replace 2D graphics |
| Port0r | yes - it loads `.pat` packs (earlier versions of this pack were used with it; this version not tested there yet) | no - no way to replace 2D graphics |

## Install

**Wanszai's ports:** extract the zip into the folder that contains `segarally.exe` (or `srally_pc.exe`),
so that `d3d11.dll`, `d3d11proxy.ini` and the `SegaRally4KTexturePack` folder sit next to
it. Start the game as usual. To uninstall, delete `d3d11.dll`, `d3d11proxy.ini`,
`d3d11proxy.log`, the README and the `SegaRally4KTexturePack` folder.

**Model 2 Emulator:** extract the zip and copy the contents of its `scripts` folder into the
emulator's `scripts` folder. Besides the HD images and `srallyc.pat` / `srallycb.pat`, it
holds the emulator's own texture-replacement files (`mode_*.ps`, `*.lua`, `model2lua.txt`).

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

Requirements: Windows, Visual Studio Build Tools (MSVC x64; the build scripts expect the
2026 Build Tools path - adjust the `vcvars64.bat` line for other versions) and Python 3.

```
cd combined
build.bat
```

The DLL is written to `combined\build\d3d11.dll`. It holds both add-ons and picks the right
one when it loads:

| Folder | Add-on for |
|---|---|
| `src\` | `segarally.exe` (MAME 0.150 based): 3D textures, HUD, capture tools, cheats |
| `srallypc\` | `srally_pc.exe` (the decompiled port): 3D textures and HUD. It reads the game's own 3D shader text from `srally_pc.exe` and adds `scene_inserts.hlsl` (fallback: `known_scene.hlsl`). The port's own full-colour textures (its Sega Rally 2 Stratos and Lakeside card) use IDs `F0xxxyyy` (their place in the port's texture picture) with ID2 = FNV-1a 32 of their pixels. HUD (`hud.inc`): the port's 2D layers are 684x384 (widescreen) and sent whole when they change; HUD groups sit on up to three 8-pixel grids (left +0, centre +94, right +188), each matched on its own; recognised squares are cleared from the copy the game gets and the HD art is drawn over the game's 2D pass with the same quad |
| `combined\` | `dispatch.c` + `build.bat`: builds both into one `d3d11.dll` |

`src\build.bat` and `srallypc\build.bat` still build each add-on on its own.

## Credits

- Artwork: ScottMadeAThing
- Wanszai, for the native PC port this add-on works with
- ElSemi's Model 2 Emulator, whose `.pat` texture-pack format the 3D textures use

## Licence

- Source code (`src/`, `srallypc/`, `combined/`): MIT, see [LICENSE](LICENSE).
- Artwork in the release downloads: Creative Commons Attribution-NonCommercial 4.0
  (CC BY-NC 4.0), see [LICENSE-ARTWORK.md](LICENSE-ARTWORK.md).

Sega Rally Championship is a trademark of Sega. This project is a fan work.
