<div align="center">

# Project Bifröst

<img src="docs/assets/bifrost.gif" alt="Project Bifröst" width="250" />

**Native 240p 3D Rendering Bridge for NDS Games on 3DS (`TWL_FIRM` / `TwlBg`)**

</div>

## Overview

When a Nintendo 3DS runs Nintendo DS software, it reboots into **`TWL_FIRM`**, locking the legacy DS ARM9/ARM7 subsystem at its original **256×192** 3D rendering resolution while the 3DS ARM11 CPU runs **`TwlBg.cxi`** in the background solely to scale that 256×192 framebuffer onto the 400×240 Top Screen.

**Project Bifröst** bridges the hardware isolation wall between the legacy TWL subsystem and the 3DS ARM11 processor so DS 3D scenes can be intercepted as hardware **`GXFIFO` (`0x04000400`)** command streams on ARM9, tunneled across the legacy boundary at 60 FPS, and rendered natively at **400×240 (15:9 true widescreen)** or **320×240 (exact 4:3)** on the 3DS's **DMP PICA200 GPU**.

For the deep-dive reverse-engineering report—including why `TwlBg` BLZ compression caused earlier black-screen crashes, `TWL_FIRM` memory isolation, `RTCom` + `LGYFB1` bandwidth math, and commercial game case studies (*Mario Kart DS*, *Pokémon Black & White*)—see **[docs/FINDINGS.md](docs/FINDINGS.md)**. For immediate 3DS hardware test steps and the multi-phase roadmap, see **[TODO.md](TODO.md)**.

---

## Dual-Channel Hardware Bridge Architecture

Because DS RAM and ARM11 RAM share zero directly memory-mapped pages during active `TWL_FIRM` execution, Project Bifröst combines two physical cross-boundary channels:

```text
┌───────────────────────────┐                     ┌──────────────────────────────────┐
│    NDS Subsystem (LGY)    │                     │      3DS ARM11 (TwlBg.cxi)       │
│                           │  1. RTCom (LGY_RTC) │                                  │
│  ARM7 ◄───────────────────┼────────────────────►│  0x0031F328 -> Plugin @ 0x201000 │
│   ▲   (Runtime ARM11 code │     0x1EC47100      │  (Uploads ARM11 code, telemetry, │
│   │    upload & RPC sync) │                     │   opt-in RAM DMPGL hook)         │
│  ARM9                     │  2. LGYFB1 HW DMA   │                                  │
│   │   VRAM_A (MODE_FB0) ──┼────────────────────►│  0x1EC11200 -> 3DS VRAM Buffer   │
│   └── 256x192x15-bit raw  │   92,145 B/frame    │  Unpacks 15-bit BFR1 packet,     │
│       GXFIFO + CRC packet │  (5.5 MB/s @ 60Hz)  │  decodes GXFIFO -> PICA200 240p  │
└───────────────────────────┘                     └──────────────────────────────────┘
```

1. **`RTCom` Control & Runtime Plugin Loader (`LGY_RTC` `0x1EC47100`)**:
   * Talks to `TWPatch`'s `RTCom` handler (`0x0031F328`) inside `TwlBg.cxi` to upload our freestanding ARMv6K plugin directly into `0x00201000` at NDS game boot—requiring **zero permanent edits to `sd:/luma/sysmodules/TwlBg.cxi`** during early hardware testing.
2. **`VRAM_A` → `LGYFB1` High-Bandwidth Data Tunnel (`0x1EC11200`)**:
   * Packs raw binary `GXFIFO` streams + CRC-16 checksums into the 15 lossless RGB555 bits of each pixel in DS `VRAM_A` (`MODE_FB0`, **92,145 lossless bytes/frame = 5.53 MB/s at 60 Hz**), preceded by an 8-pixel RGB calibration sentinel so ARM11 automatically detects `LGYFB1` Morton tiling and pixel format in 3DS VRAM.
   * When 3D is inactive (pure 2D menus), omitting the sync bar lets `TwlBg` fall back seamlessly to standard 2D DS display.

---

## Repository Structure

```text
project-bifrost/
├── common/                 # Portable C99 core shared across NDS, 3DS, and PC tests
│   ├── include/
│   │   ├── bifrost_protocol.h   # 15-bit VRAM_A packet codec, CRC-16 & RTCom RPC defs
│   │   ├── bifrost_gxfifo.h     # Nintendo DS GXFIFO (0x04000400) state machine & builder
│   │   ├── bifrost_demo_scene.h # Multi-object hierarchical GXFIFO benchmark scene
│   │   └── bifrost_arm11_blob.h # Auto-generated C array of arm11_plugin.bin
│   └── src/
├── arm11_plugin/           # Freestanding ARMv6K RTCom plugin loaded at 0x00201000
├── nds/                    # Dual-CPU (ARM7 RTCom + ARM9 GXFIFO) 4-stage test ROM
├── ctr_harness/            # Standalone 3DS 400x240 Citro3D replay & visual verifier (.3dsx)
├── tests/                  # Host C99 unit tests for 15-bit codec, CRC, and GXFIFO math
├── tools/
│   └── twlbg_tool.py       # BLZ-aware TwlBg.cxi inspector, decompressor, compressor & repacker
├── docs/
│   ├── FINDINGS.md         # Complete reverse-engineering & hardware architecture specification
│   └── assets/bifrost.gif
└── dumps/                  # (Gitignored) Local firmware dumps (TwlBg.cxi, TWPatch.3dsx)
```

---

## Building & Testing

### 1. Host Unit Tests & ARM11 Plugin (No `devkitPro` or 3DS Required)
Requires standard `gcc`, `python3`, and `arm-none-eabi-binutils`:

```bash
make test
make arm11
```

### 2. Building `project-bifrost.nds` & `ctr_harness.3dsx`
With **devkitPro** (`devkitARM`, `nds-dev`, `3ds-dev`, `citro3d`) installed at `/opt/devkitpro`:

```bash
export DEVKITPRO=/opt/devkitpro
export DEVKITARM=/opt/devkitpro/devkitARM
make all
```

Outputs:
* `nds/project-bifrost.nds` — Dual-CPU NDS benchmark & 4-stage hardware debugger ROM
* `ctr_harness/ctr_harness.3dsx` — Standalone 3DS 400×240 Citro3D `GXFIFO` + `VRAM_A` replay app

### Deploying to a 3DS SD Card
Auto-detect your mounted 3DS SD card (Windows or WSL) and copy `project-bifrost.nds` + `ctr_harness.3dsx` with SHA-256 verification:

```bash
python tools/deploy_sd.py                # or: make deploy (optional SD=I:/)
python tools/deploy_sd.py --twlbg-n3ds   # also install dumps/TwlBg_n3ds.cxi (backs up existing)
python tools/deploy_sd.py --twlbg-o3ds   # also install dumps/TwlBg.cxi (Old 3DS)
```

### 3. Inspecting or Repacking `TwlBg.cxi` Safely (BLZ-Aware)
Never patch `TwlBg.code.bin` while still BLZ-compressed. Use `tools/twlbg_tool.py`:

```bash
# Inspect ExHeader sections, BLZ integrity, SVCs, and TWPatch RTCom presence
python3 tools/twlbg_tool.py info dumps/TwlBg.cxi

# Extract & BLZ-decompress .code (0x13A800 -> 0x1A9EC0 raw bytes)
python3 tools/twlbg_tool.py extract dumps/TwlBg.cxi build/TwlBg.decomp.bin

# BLZ-recompress (with in-place dst >= src verification) and repack valid CXI
python3 tools/twlbg_tool.py repack dumps/TwlBg.cxi build/TwlBg.decomp.bin build/TwlBg.patched.cxi
```

---

## Hardware Test Controls (`project-bifrost.nds`)

Ensure your TWPatch-generated `TwlBg.cxi` (with `rtcom` enabled) is at `sd:/luma/sysmodules/TwlBg.cxi`, then launch `project-bifrost.nds` via TWiLight Menu++ (or test Stage 1 offline in melonDS):

| Button | Stage / Action |
| :---: | :--- |
| **`B`** *(Default)* | **Stage 1 — Local DS 3D Preview**: Feeds the packed `GXFIFO` stream directly to `REG_GXFIFO` (`0x04000400`) at 256×192. |
| **`A`** | **Stage 2 — `RTCom` Upload & Ping**: Uploads `arm11_plugin.bin` (936 B) to `0x00201000` over `LGY_RTC`, flushes ARM11 icache (`svc 0x7A`), and verifies `0xB1` RPC ACKs on the Bottom Screen. |
| **`X`** | **Stage 3 — `LGYFB1` `VRAM_A` Tunnel**: Switches Top Screen to `MODE_FB0`, streams 15-bit `BFR1` `GXFIFO` frames every VBlank, and displays live ARM11 3DS VRAM sync/tiling detection on the Bottom Screen. |
| **`Y`** | **Stage 4 — Opt-In `TwlBg` `DMPGL` RAM Hook**: Non-persistently hooks `TwlBg` `0x00300862` *in RAM only* (resets cleanly on reboot) and reports live 60 Hz ARM11 render-thread frame counts. |
| **`L` / `R`** | **Aspect Toggle**: Switches projection flag between **400×240 True 15:9 Widescreen** (`0.8×` horizontal focal length) and **320×240 Exact 4:3**. |
