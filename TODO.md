# Project Bifröst — TODO & Engineering Roadmap

This file tracks both **immediate next actions** (for the next session with `devkitPro` and physical 3DS hardware) and the **long-term roadmap** from our `GXFIFO` benchmark to commercial games (*Mario Kart DS*, *Pokémon Black & White*).

> **New Agent / Future Session Quick-Start:**
> 1. Read **[docs/FINDINGS.md](docs/FINDINGS.md)** first for all verified hardware constraints, `TwlBg` virtual addresses, `RTCom` disassembly notes, and bandwidth/VRAM budgets.
> 2. Run `make test && make arm11` in WSL/Linux to verify the C99 host unit tests, `arm11_plugin.bin`, and `dumps/TwlBg.cxi` BLZ integrity.
> 3. **Critical Guardrails (Do Not Repeat Past Bugs):**
>    * Never binary-patch `TwlBg`'s `.code` while BLZ-compressed; always use `tools/twlbg_tool.py extract` / `repack`.
>    * NDS `0x037F8000` (DS Shared WRAM) and 3DS `0x1FF80000` / `0xEFF80000` are **hardware-isolated** in `TWL_FIRM`—all cross-CPU traffic must go over `RTCom` (`LGY_RTC` `0x1EC47100`) and `LGYFB1` (`VRAM_A` `MODE_FB0` → `0x1EC11200`).
>    * In `TWPatch` `RTCom` (`0x0031F328`), `CMD 0x41` starts writing at **`0x00200FFC`** (`0x00201000 - 4`), `CMD 0x42` reads the icache flush length from **`*(uint32_t*)0x0020107C`**, and `CMD 0x44` branches to **`0x00201000` in 32-bit ARM mode** while expecting `r4..r11` preserved.

---

## Current Baseline (Completed)

- [x] Reverse-engineered `TwlBg.cxi` BLZ compression crash, `TWL_FIRM` memory map, `DMPGL` PICA200 context, and pre-installed `RTCom` handler (`0x0031F328`) → documented in `docs/FINDINGS.md`.
- [x] Built & verified `tools/twlbg_tool.py` (lossless BLZ decompressor, BLZ compressor with Kernel11 `dst >= src` in-place check, CXI inspector & SHA-256 repacker).
- [x] Implemented portable C99 `common/` library:
  - [x] `bifrost_protocol`: 8-pixel RGB555 calibration sentinel, `'BFR1'` packet framing, CRC-16/CCITT, and lossless 15-bit `VRAM_A` codec (92,145 bytes/frame).
  - [x] `bifrost_gxfifo`: Packed DS `GXFIFO` parser & builder (`MTX` stack, fixed-point vertices, `TRIANGLES`/`QUADS`/`TRI_STRIP`/`QUAD_STRIP` triangulation, and 400×240 `0.8×` widescreen vs. 320×240 `4:3` projection output).
  - [x] `bifrost_demo_scene` & `tests/test_runner.c` (all host unit tests passing).
- [x] Assembled freestanding ARMv6K `arm11_plugin` (1,160 bytes @ `0x00201000`, with safe Old-3DS / New-3DS `DMPGL` callsite auto-detection) and embedded into `common/include/bifrost_arm11_blob.h`.
- [x] Built & verified dual-CPU NDS 4-stage interactive test ROM (`nds/project-bifrost.nds`, 142 KB, `calico` PXI + RTC) and standalone 3DS 400×240 Citro3D replay harness (`ctr_harness/ctr_harness.3dsx`, 156 KB) in Ubuntu 24.04 WSL `devkitPro`.

---

## Immediate Next Steps (First 3DS Hardware Session)

### 1. Build `.nds` and `.3dsx` Binaries with `devkitPro`
- [x] Run `make all` on a setup with `devkitPro` (`devkitARM`, `nds-dev`, `3ds-dev`, `citro3d` at `/opt/devkitpro`) to compile:
  - `nds/project-bifrost.nds`
  - `ctr_harness/ctr_harness.3dsx`
- [x] Resolve header/API differences against installed `libnds`/`calico` (switched ARM9↔ARM7 IPC to `calico` `PxiChannel_User0`, ARM7 RTC to `rtcReadRegister8`/`rtcWriteRegister8`, and `ctr_harness` shader rule to `$(bin2o)`).
- [ ] *(Optional offline check)* Boot `nds/project-bifrost.nds` in **melonDS** (confirm Stage 1 local 3D scene spins and `[X]` displays the `VRAM_A` sync bar + data pixels without hanging when `RTCom` times out) and boot `ctr_harness/ctr_harness.3dsx` in **Azahar / Citra** (confirm 400×240 15:9 vs. 320×240 4:3 rendering).

### 2. Run the 4-Stage Hardware Bring-Up on Physical 3DS
- [ ] Confirm a working TWPatch-generated `TwlBg.cxi` (with `rtcom` enabled, matching `dumps/TwlBg.cxi`) is placed at `sd:/luma/sysmodules/TwlBg.cxi` and verify TWiLight Menu++ boots cleanly.
- [ ] Copy `nds/project-bifrost.nds` (and optionally `ctr_harness/ctr_harness.3dsx`) to the 3DS SD card and launch `project-bifrost.nds` via TWiLight Menu++.
- [ ] **Stage 1 (`[B]` / Default — Local DS 3D Preview)**:
  - Verify central cube + orbiting pyramid render cleanly on the DS 3D engine (256×192) and Bottom Screen diagnostics update at 60 Hz.
- [ ] **Stage 2 (`[A]` — `RTCom` Upload & Ping)**:
  - Press `[A]` to upload `arm11_plugin.bin` to `0x00201000` and send `BIFROST_RPC_PING` (`0x10`).
  - Expected Bottom Screen result: `ARM11 RPC: ONLINE (ACK 0xB1 #...)`.
  - *Troubleshooting note*: `3dbrew` documents `LGY_RTC` `CLKADJ` (`+0x12`) as bit-reversed relative to `FREE` (`+0x13`), which `nds/arm7/source/main.c` currently compensates for. If `ACK` returns `0x8D` (bit-reversed `0xB1`) or upload fails checksum, toggle `CLKADJ` bit order between MSB-first and LSB-first in `rtc_write_reg1()` / `rtc_read_reg1()`.
- [ ] **Stage 3 (`[X]` — `LGYFB1` `VRAM_A` Tunnel Telemetry)**:
  - Press `[X]` to switch Top Screen to `MODE_FB0` (`VRAM_A`) and stream 15-bit `BFR1` packets.
  - Record the Bottom Screen probe flags (`Sync=`, `Tile=`, `BFR1=`) and add an RPC readback for `g_vram_hit_addr` (`0x1F3xxxxx`) so we lock in the exact 3DS VRAM address, pixel format (`RGB555`/`RGBA5551`/`RGBA8`), and 8×8 Morton-tile / 90° rotation layout of `LGYFB1`.
- [ ] **Stage 4 (`[Y]` — Opt-In RAM-Only `TwlBg` `DMPGL` Frame Hook)**:
  - Press `[Y]` to install the non-persistent RAM hook at `TwlBg` `0x00300862` (`svc 0x7C` + `svc 0x7A`).
  - Confirm `DMPGL Hk: ACTIVE` and `FrmLo` incrementing smoothly at 60 Hz without freezing `TwlBg` or breaking the Bottom Screen.

---

## Broader Project Roadmap

### Phase 2 — Live 400×240 `GXFIFO` Rendering Inside `TwlBg`
- [ ] Implement the exact 8×8 Morton-untiling (and portrait rotation) reader for `LGYFB1`'s 3DS VRAM capture buffer based on Stage 3 hardware telemetry.
- [ ] Map `TwlBg`'s internal `DMPGL` vertex/shader functions around `0x0030084A`, `0x003053C4`, `0x003054B8`, `0x0031C01A`, and `0x0031C1B8` (`glUniformMatrix4fv`, VBO / client-array pointer setup, depth test enable, and `glDrawArrays`).
- [ ] Expand ARM11 code space beyond the initial 4 KB `0x00201000` `RTCom` page (either allocating executable pages dynamically from the bootstrap stub or linking into `TwlBg.cxi` via `tools/twlbg_tool.py repack`).
- [ ] Link `common/src/bifrost_protocol.c` + `bifrost_gxfifo.c` into the ARM11 `TwlBg` renderer so `project-bifrost.nds` renders live at **native 400×240** on the 3DS Top Screen inside `TWL_FIRM`!

### Phase 3 — Textures, Hardware Lighting & Top-Screen 2D HUD
- [ ] **Texture & Palette Streaming (`BIFROST_PKT_TEX_DELTA` `0x02`)**:
  - Track dirty 4 KB blocks of DS Texture VRAM (≤ 512 KB) and Texture Palette VRAM (≤ 96 KB) on ARM9.
  - Decode DS texture formats (`A3I5`, `4bpp`, `8bpp`, `A5I3`, `4x4` texel-compressed format 5, `direct 16bpp`) on ARM11 into cached PICA200 `RGBA5551` / `RGBA4` / `ETC1A4` textures inside the ~2.5–3.0 MB of free 3DS VRAM.
- [ ] **DS Hardware Lighting & UV Transforms**:
  - Add `NORMAL`, `TEXCOORD` transformation modes, `DIF_AMB`, `SPE_EMI`, `LIGHT_VECTOR`, `LIGHT_COLOR`, and `POLYGON_ATTR` culling/alpha/fog semantics to `bifrost_gxfifo.c`.
- [ ] **Top-Screen 2D HUD Overlay (`BIFROST_PKT_OAM_HUD` `0x03`)**:
  - Mirror Engine A's 1 KB `OAM` (128 sprites), 1 KB 2D palettes, 2D BG scroll/control registers, and dirty HUD tile deltas (~2–4 KB/frame) across `LGYFB1` so `TwlBg` composites crisp 2D UI over the 400×240 3D scene.
  - Maintain automatic fallback to unmodified 2D video whenever 3D is disabled on pure 2D menu screens.

### Phase 4 — First Commercial Game Target: *Mario Kart DS*
- [ ] **TWL 134 MHz & DSi Extended RAM (`0x0C400000`) Capture Runtime**:
  - Run ARM9 at 134 MHz (2× DS clock) and store capture buffers + `VRAM_A` texture shadows inside the upper 12 MB DSi Extended RAM unused by NTR games, freeing `VRAM_A` to serve as our `MODE_FB0` → `LGYFB1` DMA transmitter without affecting the Bottom Screen minimap (`VRAM_C`/`D`).
- [ ] **Automated `NitroSDK` Signature Patcher**:
  - Scan ARM9 binaries for standard `NitroSDK` functions (`MI_SendGXCommand*` / `DMA3` GXFIFO transfers, `GX_BeginLoadTex` / `GX_EndLoadTex`, `G3_SwapBuffers`, `VBlankIntr`) and inject capture hooks automatically.
- [ ] **ARM11 Display-List (`NSBMD`) VBO Caching**:
  - Tag/hash static `DMA3` display lists (tracks, karts, item boxes) so ARM11 caches compiled VBOs in 3DS memory on course load—reducing steady-state race traffic from ~60 KB/frame to **~4–8 KB/frame** at locked 60 FPS.
- [ ] Pair with existing 15:9 widescreen frustum-culling cheat patch for full un-cropped 400×240 racing.

### Phase 5 — Broader Game Compatibility & *Pokémon Black & White* (Gen 5)
- [ ] **`DISPCAPCNT` Render-to-Texture Emulation (`BIFROST_PKT_DISPCAP` `0x04`)**:
  - Intercept DS `DISPCAPCNT` (`0x04000064`) writes and snapshot `TwlBg`'s own 400×240 PICA200 framebuffer inside 3DS VRAM so battle transition swirls, *Psychic* distortion waves, and motion-blur effects render natively at 400×240 instead of capturing `VRAM_A` packet data.
- [ ] **LRU Streaming Cache for Seamless Open Worlds**:
  - Support continuous 16–64 KB overworld chunk streaming (*Castelia City*, *Skyarrow Bridge*) via LRU texture/VBO eviction within the 3DS VRAM budget.
- [ ] **`TWLSDK` & Inline Register Support**:
  - Support DSi-Enhanced (`TWLSDK`) resident-ARM9 hooks across dynamic ARM9 overlay reloads, automated literal-pool scanning for inline `0x04000400..0x040005FF` writes, and per-game profile configs (400×240 vs. 320×240, dual-screen 30 FPS 3D handling).
