<div align="center">

# Project Bifröst

<img src="docs/assets/bifrost.gif" alt="Project Bifröst" width="180" />

**Native 240p 3D rendering for Nintendo DS games on a (New) Nintendo 3DS**

</div>

> [!WARNING]
> **Experimental software.** Bifröst patches `TwlBg` (the 3DS's DS-mode background process) and talks to undocumented LCD/GPU hardware. It has only been tested on a **New 3DS** running Luma3DS. Use at your own risk, keep a full SD backup, and read the [hardware safety note](#hardware-safety) before experimenting with anything touching the LCD/parallax-barrier registers.

## Overview

When a 3DS runs Nintendo DS software it reboots into **`TWL_FIRM`**. The DS ARM9/ARM7 are hardware-locked to the original **256×192** 3D output, while the 3DS ARM11 runs **`TwlBg.cxi`** purely to upscale that framebuffer onto the 400×240 top screen.

**Project Bifröst** crosses that isolation wall. It captures DS 3D hardware command streams (**`GXFIFO`**, `0x04000400`) on the ARM9, tunnels them to the ARM11 at 60 FPS, and translates them for the 3DS's **PICA200 GPU** running at native **400×240 (15:9)** or **320×240 (4:3)**.

For the full reverse-engineering write-up (BLZ compression, `TWL_FIRM` memory map, `RTCom`, `LGYFB1` bandwidth, hardware findings) see **[docs/FINDINGS.md](docs/FINDINGS.md)**. The engineering log and roadmap live in **[TODO.md](TODO.md)**.

<div align="center">

<img src="docs/assets/demo.gif" alt="Mario Kart DS running at native 400×240 on a New 3DS" width="480" />

<br />

<img src="docs/assets/scr1.jpg" alt="Mario Kart DS on a New 3DS top screen (1/3)" width="32%" />
<img src="docs/assets/scr2.jpg" alt="Mario Kart DS on a New 3DS top screen (2/3)" width="32%" />
<img src="docs/assets/scr3.jpg" alt="Mario Kart DS on a New 3DS top screen (3/3)" width="32%" />

<sub>*Mario Kart DS* running through Bifröst at native 400×240 on a physical New 3DS.</sub>

</div>

## Status

Verified on a physical **New 3DS** (Luma3DS, TWiLight Menu++ / `nds-bootstrap`):

| Area | Status |
| :--- | :--- |
| Included demo ROM (`project-bifrost.nds`, 5 scenes incl. textures & lighting) | ✅ 60 FPS, ~100% packet CRC |
| All 7 DS texture formats, `POLYGON_ATTR`, DS lighting | ✅ Working |
| Embedded ARM11 renderer inside `TwlBg_n3ds` (PICA200) | ✅ Working |
| *Mario Kart DS* (patched at build time, DSi mode + 133 MHz) | 🟡 Playable: ~15 FPS on heavy courses, ~30 FPS on light ones; visual polish pending |
| Remaining DS GPU features (toon, fog, edge marking, shadows, …) | 🟡 Partial, see [missing GPU features](#missing-gpu-features) below |
| 2D HUD overlay (`OAM_HUD`) | ⬜ Planned |
| Dual-screen rendering | ⬜ Planned; for now only the top screen is rendered |
| Old 3DS (`TwlBg.cxi`) | ⬜ Planned |
| Other commercial games (e.g. *Pokémon Black & White*) | ⬜ Planned |
| Sleep-mode wake, rare screen freezes | 🐞 Known issues, see [TODO.md](TODO.md) |
| Stereoscopic 3D | ⛔ On hold ([hardware safety](#hardware-safety)) |

### Missing GPU features

DS 3D hardware features not yet translated to the PICA200. Games still run, but these effects are missing or approximated.

| Feature | DS hardware | Current behavior |
| :--- | :--- | :--- |
| Shadow volumes | `POLYGON_ATTR` mode 3 | Drawn as ordinary modulated geometry (e.g. stretched kart shadows in *Mario Kart DS*); needs 2-pass `D24S8` stencil |
| Toon / highlight shading | `POLYGON_ATTR` mode 2, `TOON_TABLE` | Falls back to plain `MODULATE` |
| Edge marking & wireframe | `DISP3DCNT` edge marking, `EDGE_COLOR`, `alpha == 0` wireframe | Solid triangles only (wireframe works in `pc_previewer`) |
| Fog | `FOG_COLOR`, `FOG_OFFSET`, `FOG_TABLE`, `POLYATTR_FOG` | Ignored (could map to the PICA200 fog LUT) |
| Clear color / rear plane | `CLEAR_COLOR`, `CLEAR_DEPTH`, rear-plane bitmap | Fixed navy clear color |
| Translucency details | W-buffer, `SWAP_BUFFERS` auto-sort, `poly_id` overdraw guard | 🟡 Basic alpha blending only |
| Viewport | `VIEWPORT` | Ignored, always full 400×240 / 320×240 |
| Anti-aliasing | `DISP3DCNT` | Not emulated |
| Render-to-texture | `DISPCAPCNT` (`BIFROST_PKT_DISPCAP`) | Not emulated (battle transitions, blur) |
| Visibility tests | `BOX_TEST`, `POS_TEST`, `VEC_TEST` | Consumed, results not returned to the DS |


## How it works

Two physical channels cross the DS ↔ 3DS boundary:

```text
┌───────────────────────────┐                     ┌──────────────────────────────────┐
│    NDS subsystem (LGY)    │                     │       3DS ARM11 (TwlBg.cxi)      │
│                           │  1. RTCom (LGY_RTC) │                                  │
│  ARM7 ◄───────────────────┼────────────────────►│  Embedded Thumb plugin (RPC,     │
│   ▲      control / debug  │     0x1EC47100      │  PEEK32 debugger)                │
│   |                       │                     │                                  |
│  ARM9 (captures GXFIFO,   │                     │                                  │
│   │    textures, palettes)│  2. LGYFB1 DMA      │  arm11_renderer: decodes BFR1    │
│   └── VRAM_A (MODE_FB0) ──┼────────────────────►│  packets, replays them on the    │
│       256×192×15-bit      │   92,145 B/frame    │  PICA200 at 400×240              │
│       payload + CRC-16    │  (~5.5 MB/s @ 60Hz) │  (hooked into nngxSwapBuffers)   │
└───────────────────────────┘                     └──────────────────────────────────┘
```

1. **`RTCom`**: a control channel exposed by TWPatch's `RTCom` handler inside `TwlBg`. Used for RPC and live memory-peek debugging.
2. **`LGYFB1` tunnel**: packed binary packets (`BFR1`, CRC-16 protected) are written into the 15 lossless bits of each pixel of DS `VRAM_A`, which the 3DS legacy framebuffer DMA copies into ARM11-visible memory.

The ARM11 renderer is compiled to a freestanding binary and **embedded into `TwlBg.cxi` at build time** (dynamic runtime code upload is not possible on `TWL_FIRM`, see FINDINGS §8).

## Repository layout

```text
common/          Portable C99 core: protocol codec, GXFIFO state machine, textures, DL cache
arm11_plugin/    Freestanding Thumb-1 RTCom plugin embedded in TwlBg
arm11_renderer/  Freestanding ARM11 PICA200 renderer embedded in TwlBg
nds/             Dual-CPU (ARM7 + ARM9) demo / hardware debugger ROM
nds_capture/     ARM9 capture runtime injected into commercial ROMs (extended RAM)
ctr_harness/     Standalone 3DS (.3dsx) renderer used for emulator/hardware validation
pc_previewer/    OpenGL PC previewer (can display melonDS output over TCP)
tests/           Host unit tests
tools/           TwlBg.cxi tool, ROM patcher, SD deploy script, melonDS bridge
docs/            Findings, annotated TwlBg reference, assets
```

## Legal & what you must supply yourself

This repository contains **only original source code and documentation**. It does **not** contain, and you must not submit to it:

* Nintendo firmware or system files (`TwlBg.cxi`, BIOS, NAND, etc.)
* commercial game ROMs or patched versions of them
* compiled binaries derived from the above

You must bring your own:

* **`TwlBg.cxi`** dumped from your own console (New 3DS: `dumps/TwlBg_n3ds.cxi`; Old 3DS: `dumps/TwlBg.cxi`). The `dumps/` directory is gitignored.
* **Game ROMs** dumped from cartridges you own (for example *Mario Kart DS*). They are patched locally by `tools/patch_nds_bifrost.py`; nothing is distributed.

[`docs/twlbg_n3ds_ref.c`](docs/twlbg_n3ds_ref.c) is original, annotated pseudocode describing behavior we observed. It is documentation only and is not compiled.

Project Bifröst is an independent research project, not affiliated with or endorsed by Nintendo. *Nintendo DS*, *Nintendo 3DS*, *Mario Kart DS* and *Pokémon* are trademarks of their respective owners.

## Building

### 1. Host tests (no 3DS or devkitPro needed)

Requires `gcc`, `make`, `python3`, and `arm-none-eabi-binutils` (for the ARM11 plugin):

```bash
make test      # C99 host unit tests
make arm11     # assemble the ARM11 RTCom plugin
```

### 2. Full build (devkitPro)

Install [devkitPro](https://devkitpro.org/) with `devkitARM`, `nds-dev`, `3ds-dev` and `citro3d` (Linux, macOS, or WSL), then:

```bash
export DEVKITPRO=/opt/devkitpro
export DEVKITARM=$DEVKITPRO/devkitARM
export PATH=$DEVKITARM/bin:$DEVKITPRO/tools/bin:$PATH
make all
```

Outputs:

* `nds/project-bifrost.nds`: demo ROM and hardware debugger
* `ctr_harness/ctr_harness.3dsx`: standalone 3DS renderer (runs in [Azahar](https://azahar-emu.org/) too)
* `dumps/TwlBg_n3ds_bifrost.cxi`: your `TwlBg_n3ds.cxi` with the Bifröst plugin + renderer embedded (only if you placed the original in `dumps/`)

### 3. Patching `TwlBg.cxi`

`TwlBg`'s code is BLZ-compressed; **never patch it by hand**. Use the tool:

```bash
python3 tools/twlbg_tool.py info dumps/TwlBg_n3ds.cxi
python3 tools/twlbg_tool.py embed-inner dumps/TwlBg_n3ds.cxi \
    arm11_plugin/build/arm11_plugin.bin dumps/TwlBg_n3ds_bifrost.cxi \
    --renderer arm11_renderer/build/arm11_renderer.bin
```

(`make twlbg` does this for you.)

### 4. Patching a commercial ROM (optional)
**Warning: only working with Mario Kart DS (USA) for now!**
```bash
make nds_capture
python3 tools/patch_nds_bifrost.py analyze  my_game.nds
python3 tools/patch_nds_bifrost.py patch    my_game.nds dumps/my_game_bifrost.nds
```

The ROM must be run in **DSi mode with the 133 MHz (TWL) CPU speed** through TWiLight Menu++ / `nds-bootstrap`. See [TODO.md](TODO.md) (Phase 4c) for details.

### 5. Deploying to an SD card

```bash
python tools/deploy_sd.py            # or: make deploy
```

The script automatically finds your 3DS's SD card, makes a one-time full SD backup (to the gitignored `dumps/sd_backup/`), copies files with SHA-256 verification, installs `dumps/TwlBg_n3ds_bifrost.cxi` to `sd:/luma/sysmodules/TwlBg.cxi` when present and ejects safely.

If `dumps/mkds_bifrost.nds` exists (your patched *Mario Kart DS* ROM), it is also copied to the SD card, as `loki.nds`. "loki" is just a development shorthand for that ROM.

### PC previewer and melonDS bridge

```bash
make pc_previewer && pc_previewer/bifrost_preview --scene 1
make melonds      # clones and patches melonDS 1.1 into external/ (needs cmake, ninja)
```

## Demo ROM controls (`project-bifrost.nds`)

Install your patched `TwlBg.cxi` at `sd:/luma/sysmodules/TwlBg.cxi` (with Luma3DS "external modules" enabled), then launch the ROM via TWiLight Menu++ or test the local DS preview in melonDS.

| Button | Action |
| :---: | :--- |
| **`B`** (default) | Stage 1: local DS 3D preview at 256×192 |
| **`A`** | Stage 2: upload/ping the ARM11 `RTCom` plugin (`0xB1` RPC ACK on the bottom screen) |
| **`SELECT`** | Step through live `PEEK32` ARM11 memory/telemetry presets |
| **`X`** | Toggle the `LGYFB1` tunnel (Stage 3/4): ARM11 renders the stream natively at 400×240 |
| **`Y`** | Toggle the opt-in RAM-only `DMPGL` hook (legacy Stage 4 experiment) |
| **`L`** / **`R`** | Toggle 15:9 (400×240) / 4:3 (320×240) |
| **D-Pad ←/→** | Switch test scene (cube, stress grid, aspect framing, textured gallery, lit showcase) |
| **D-Pad ↑/↓** | Change stress mode |
| **`START`** | Cycle ARM11 diagnostic stage gates (`G0..G3`) |

## Hardware safety

Never write to the LCD parallax-barrier registers (`0x1ED02000` / `0x1ED02004`) per frame or enable `PDC0` column-interleaved stereo with a single-buffered right-eye framebuffer. An early prototype did exactly that and caused **temporary LCD image retention** on a real New 3DS. Details and recovery steps: [docs/FINDINGS.md §8.14](docs/FINDINGS.md). Stereoscopic output is on hold until the official `gsp`/`qtm` barrier sequence is understood.

## Contributing

Contributions are welcome, especially hardware testing, Old 3DS porting, and new game profiles. See [CONTRIBUTING.md](CONTRIBUTING.md) and the roadmap in [TODO.md](TODO.md).

## License

See [LICENSE](LICENSE) (MIT-based, with an additional restriction on specific parties (Anthropic); read it before reusing the code).
