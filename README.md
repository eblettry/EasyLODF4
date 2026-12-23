# EasyLODF4

The Fallout 4 version of EasyLod: a port of
[lodlite](https://github.com/YoucefNabil/lodlite) (EasyLod, by YoucefNabil, GPL-3.0) to
Fallout 4. It adds EasyLODF4 (`EasyLODF4.exe`, the `lodlite_fo4` build target): a standalone
Windows tool with a small window that reads a deployed Fallout 4 install (Vortex or manual, no
MO2 needed) and builds, from the load order as installed:

- **terrain LOD** from the final landscape heights;
- **object LOD** from the LOD models plugins assign, static collections included;
- **generated LOD** for large objects that have no LOD model, simplified from their full models;
- **the player's save**: quest-switched objects as they are in that game (the Prydwen, the
  Constitution), scrapped objects left out, and **settlement builds** given LOD;
- **grass LOD**: grass billboards and a grass carpet laid on the ground, from each landscape
  texture's grass, with density, thickness and height settings;
- a shared **object texture sheet** (256/512/1024 pixels a texture), as the game's own LOD;
- **colours as in game**: material swaps (MSWP) and grayscale-to-palette materials baked in.
- **incremental updates**: a rebuild redoes only the tiles, sheet pages and textures whose
  inputs changed (settlements, quest state, mods), and can update the installed mod in place;
- an **F4SE plugin** (`src/f4se/`, one DLL for the original game, next-gen and Anniversary, F4SE
  messaging only) that runs those updates in the background after each save.

The output is one folder and a .zip to install as a mod, with no plugin. Version 1.2, tested in game on one large Vortex load order;
reports from other setups are welcome (attach the log).

Code: `src/fo4/` (the tool, object and grass LOD, save reading, texture sheet, window), with
Fallout 4 readers in `src/core/vfs/Ba2.*`, `src/core/vfs/GameData.*` and `src/core/material/`.
Build: the CMake target `lodlite_fo4` (Visual Studio), or `tools/build-fo4-mingw.sh` to
cross-build `EasyLODF4.exe` on Linux with MinGW-w64. Texture decoding uses
[bcdec](https://github.com/iOrange/bcdec) (MIT / Unlicense).

The original lodlite README follows.

---

# EasyLod - lodlite

Zero-plugin, incremental distant LOD builder and SKSE runtime for **Skyrim Special Edition (AE 1.6.1170)** + **Mod Organizer 2**, by **Mentally0Unstable**.

lodlite automatically builds object, tree, and terrain LOD directly from your active MO2 load order before the game launches — rebuilding only what changed (~2 seconds when nothing changed) — replacing the manual TexGen / DynDOLOD / xLODGen output workflow with **no generated `.esm`/`.esp` plugins**.

## Features

- **One-button incremental LOD in MO2:** Runs automatically before `skse64_loader.exe` / `SkyrimSE.exe` starts (or on demand from MO2's Tools menu → `lodlite: Update LOD`). Rebuilds only chunks/tiles whose plugins, meshes, textures, or BOS swaps changed.
- **Zero generated plugins:** No `DynDOLOD.esm`, `DynDOLOD.esp`, or `Occlusion.esp`. Safe to enable, disable, or update mid-playthrough without affecting save plugin order.
- **Object LOD + AutoLod:** Uses shipped `_lod` models from vanilla/mods when available and automatically simplifies full models with `meshoptimizer` when none exist (with refraction shader filtering, ground-blend skirt removal, MODS alternate textures, BOS `_SWAP.ini` support, and BC7 object atlasing).
- **Tree LOD:** GPU-baked crossed-card tree impostors cached by content hash, matching the active modlist's exact tree meshes and textures.
- **Terrain LOD:** Generates `.btr` terrain & water meshes (including water-only ocean tiles) plus linear-light diffuse and normal maps directly from `LAND` records, matching TruePBR / Community Shaders landscapes.
- **PGLite / TruePBR aware:** Reads `PBRNifPatcher` configs directly so distant object and terrain LOD follow your PBR setup without needing pre-patched meshes.
- **Standalone texture stitching:** Automatically derives stitch rules from shipped LOD textures and synthesizes `*noalpha` textures without requiring `DynDOLOD` to be installed (if `Tools\DynDOLOD\Configs` is present, its rules are used as an optional bonus).
- **SKSE Runtime (`lodlite.dll`):**
  - **MidRing:** Replaces Skyrim's buggy large-reference loader with a multithreaded Havok-safe full-model clone ring across all plugins (fixes non-ESM / overridden large refs and gives TruePBR across `uLargeRefLODGridSize`).
  - **StandIns:** Keeps child-world city LOD visible in loaded exterior cells without an ESP.
  - **Dynamic LOD:** Runtime quest-stage / enable-parent switching and night-glow LOD clones.

## Requirements

- **Skyrim Special Edition 1.6.1170 (AE)** — offsets are 1.6.1170-only.
- **SKSE64** for 1.6.1170.
- **Address Library for SKSE Plugins (AE)**.
- **Mod Organizer 2** (MO2 2.5+).
- **Recommended:** **LOD Refresh Bug Fix** (`SkyrimLODFixes.dll`) — fixes vanilla engine LOD manager cleanup on fast-travel/worldspace changes and a tree-LOD culling race crash.
- **Recommended asset packs (keep enabled):** `DynDOLOD Resources SE` and any static `_lod` mesh packs your modlist uses (`Far Object LOD Improvement Project`, `ERM`, `Mountain LOD Helper`, etc.). These are input mesh libraries, not tool outputs.

## Installation

There are two files to install:

1. **SKSE Plugin (`EasyLod-lodlite-SKSE-<version>.zip`)**
   - Install with **Mod Manager Download** in MO2 like any regular SKSE mod (provides `SKSE\Plugins\lodlite.dll` and `lodlite.ini`) and enable it.
2. **MO2 Plugin (`EasyLod-lodlite-MO2-Plugin-<version>.zip`)**
   - **Manual Download**: extract the `lodlite` folder (`__init__.py` and `lodlite_cli.exe`) into `<Your MO2 Instance>\plugins\lodlite\`.
   - Restart Mod Organizer 2 so it loads the plugin.
3. **Disable old generated LOD outputs** (so they don't conflict with `lodlite - Output`):
   - Disable `DynDOLOD Output` (and `DynDOLOD.esm` / `DynDOLOD.esp` / `Occlusion.esp` if starting a new save or after cleaning).
   - Disable `DynDOLOD DLL NG`.
   - Disable `TexGen Output`.
   - Disable `xLODGen Output`.
4. **Launch Skyrim via MO2:**
   - On first launch, lodlite automatically creates and enables the mod `lodlite - Output` at highest priority and builds LOD for all worldspaces in your load order (~5–10 minutes cold on large modlists; ~2 seconds on subsequent launches with no changes).
   - You can also run updates manually via MO2's **Tools → lodlite: Update LOD**.

## Configuration

- **Runtime (`Data\SKSE\Plugins\lodlite.ini`):** Toggle `[MidRing]`, `[StandIns]`, and `[Dynamic]`, or adjust `fDistanceScale`, `fNightStart`, `fNightEnd`, and `iMaxActive`.
- **MidRing performance tuning:** MidRing uses your existing `SkyrimPrefs.ini` `[General] uLargeRefLODGridSize` (e.g. `11`, `9`, `7`, or `5`). Lowering it reduces distant full-model GPU load; setting `[MidRing] bEnabled = 0` falls back to vanilla engine large refs.
- **MO2 plugin settings:** In MO2 **Settings → Plugins → lodlite**, configure `output_mod`, `runtime_mod`, and `executables`. Unchecking the `lodlite - Output` mod in MO2 turns lodlite builds off cleanly.
- **Logs:**
  - Build log: `<MO2 Instance>\logs\lodlite.log`
  - Runtime SKSE log: `Documents\My Games\Skyrim Special Edition\SKSE\lodlite.log`

## Current Alpha Limitations

- **Skyrim AE 1.6.1170 + MO2 only** (no SE 1.5.97, VR, or Vortex plugin yet).
- **Dynamic LOD animations** (e.g. spinning windmill sails at LOD distance) are still work-in-progress; quest-stage switching and night-glow LOD are active.
- **Occlusion (`TVDT`)** is not injected yet (parked unless performance testing shows a need).
- **City LOD sheets without `TexGen Output`:** Far city sheets beyond `MidRing` fall back to `DynDOLOD Resources SE` textures rather than 3D-rendered TexGen sheets.

## Building From Source

Windows, Visual Studio 2022 (MSVC), CMake, Ninja, and vcpkg (manifest mode):

- CLI: `build.cmd Release` → `build\Release\lodlite_cli.exe`
- SKSE runtime: clone [CommonLibSSE-NG](https://github.com/CharmedBaryon/CommonLibSSE-NG) into `runtime\extern\CommonLibSSE-NG` (or set `COMMONLIB_SSE_PATH`), then run `runtime\build.cmd Release` → `runtime\build\Release\lodlite.dll`
- Release archives: `tools\package.ps1` → `out\release\EasyLod-lodlite-SKSE-<version>-alpha.zip` & `EasyLod-lodlite-MO2-Plugin-<version>-alpha.zip`

## Credits

- **nifly** by ousnius (GPL-3.0) — NIF reading and writing.
- **meshoptimizer** by Arseny Kapoulkine (MIT) — terrain and AutoLod mesh simplification.
- **DirectXTex** (MIT) — DDS encoding/decoding and linear-light mip generation.
- **CommonLibSSE-NG** (MIT) — SKSE AE runtime integration.
- Terrain LOD material selection and texture baking logic ported from **PenguLOD** (GPL-3.0). Occlusion TVDT layout learned from **PenguLOD** and **AnvilLOD** (GPL-3.0) and validated against xLODGen / DynDOLOD by Sheson.

## License

**GNU General Public License v3.0** — see [LICENSE](LICENSE) (required by [nifly](https://github.com/ousnius/nifly) and terrain bake portions ported from PenguLOD).
