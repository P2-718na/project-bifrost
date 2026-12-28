# Project Bifröst — TODO & Engineering Roadmap

This file tracks **completed hardware milestones**, **immediate Stage 4 next steps** (for a fresh session with `devkitPro` and physical New 3DS hardware), and the **long-term roadmap** toward commercial games (*Mario Kart DS*, *Pokémon Black & White*).

> **Naming note:** `loki.nds` throughout this file is a development shorthand for the patched *Mario Kart DS* ROM (`dumps/mkds_bifrost.nds`). `tools/deploy_sd.py` reads `dumps/mkds_bifrost.nds` (or a legacy `dumps/loki.nds`) and copies it to the SD card as `roms/nds/loki.nds`.

> **New Agent / Future Session Quick-Start:**
> 1. Read **[docs/FINDINGS.md](docs/FINDINGS.md)** (especially **Section 8: Real New 3DS Hardware Bring-Up Findings**) for all verified virtual addresses, `RTCom` ABI, `LGYFB1` VRAM layout, and boot-time embedding rules.
> 2. Run `make all` in WSL (`/opt/devkitpro/devkitARM/bin:/opt/devkitpro/tools/bin`) to run host tests, assemble `arm11_plugin.bin`, generate `dumps/TwlBg_n3ds_bifrost.cxi`, and build `nds/project-bifrost.nds` + `ctr_harness/ctr_harness.3dsx`.
> 3. Deploy to SD card with `python tools/deploy_sd.py` (deploys `dumps/TwlBg_n3ds_bifrost.cxi` by default when present; use `--no-twlbg` to skip; full 2.64 GB backup already exists in gitignored `dumps/sd_backup/`; script auto-verifies SHA-256 and safely ejects via Win32 IOCTL).
> 4. **Critical Guardrails (Hardware-Verified — Do Not Repeat Past Bugs):**
>    * Never patch `TwlBg`'s `.code` while BLZ-compressed; always use `tools/twlbg_tool.py`.
>    * **`0x00300000` is unmapped at runtime** after `TwlBg` boots into DS mode! The live executable segment is **`0x00100000 .. 0x001281CC`** (copied from file `0x0031F040 .. 0x0034720C` at `0x00300150` before `svc 0x7A`).
>    * Do **not** use dynamic runtime code upload (`CMD 0x41`/`0x42`) — `0x00201000` is `XN` on stock/Luma `TWL_FIRM` and user-mode ARM11 cannot flush L1 D/I caches (`mcr p15`). Embed code at **build time** before `svc 0x7A`.
>    * `svc 0x7C` in `TwlBg` is `KernelSetState`, **not** `svcBackdoor` (`0x7B`).
>    * `RTCom` uses symmetric `bit_reverse8` (`M1`) on both `RtcReg_ClockAdj` (`+0x12`) and `RtcReg_User` (`+0x13`), and ends transactions with **`CMD 0xFE`** (not `0x83`).
>    * NDS `0x037F8000` and 3DS `0x1FF80000`/`0xEFF80000` are hardware-isolated in `TWL_FIRM`; cross-CPU traffic uses `RTCom` (`0x1EC47100`) and `LGYFB1` (`VRAM_A` `MODE_FB0` → `0x1F3A8180`).
>    * **HARDWARE SAFETY — DO NOT WRITE `0x1ED02004` (`LCD_PARALLAX_PWM`) / `0x1ED02000` (`LCD_PARALLAX_CNT`) PER FRAME OR DRIVE `PDC0` STEREO BIT `0x20` WITH ASYMMETRIC / SINGLE-BUFFERED RIGHT-EYE FRAMES**: On physical New 3DS, a prototype that re-wrote `0x1ED02004 = 0x0A390A39` and `0x1ED02000 = 0x00010001` every VBlank while feeding a single-buffered / sub-60 Hz `right_fb` into `PDC0` `(format & ~0x40) | 0x20` caused severe **flickering LCD DC-bias image retention** (a ghost MKDS frame on the right side of the Top LCD that persisted across a reboot before gradually fading on a bright white 2D screen with 3D OFF). **Do NOT touch parallax-barrier MMIO or `PDC0` stereo mode again** until official `gsp`/`qtm` New 3DS barrier initialization, strict transition-only (never per-frame!) PWM/barrier writes, and double-buffered lock-step left/right frame presentation are fully verified. See [docs/FINDINGS.md](docs/FINDINGS.md) Section 8.14 for exact rules and recovery steps.
>    * Never commit `dumps/`, `sd_backup/`, or compiled binaries (`*.cxi`, `*.nds`, `*.3dsx`, `*.bin`, `*.elf`), and do not push unless asked.

---

## Completed & Hardware-Verified (New 3DS)

- [x] Reverse-engineered `TwlBg.cxi` BLZ compression, `TWL_FIRM` memory map, `TWPatch` `RTCom`, and real N3DS runtime layout → documented in [docs/FINDINGS.md](docs/FINDINGS.md).
- [x] Built `tools/twlbg_tool.py` (lossless BLZ decompress/compress with Kernel11 `dst >= src` safety check, `embed-inner`, `patch-dbg`, `info`, `repack`).
- [x] Built `tools/deploy_sd.py` (resumable full SD backup to `dumps/sd_backup/`, SHA-256 verified copy, automatic `TwlBg.cxi` upgrade/backup, locale-independent Win32 safe eject).
- [x] Implemented portable C99 `common/` library (`bifrost_protocol`, `bifrost_gxfifo`, `bifrost_demo_scene`) + passing host unit tests (`tests/test_runner.c`).
- [x] Built dual-CPU NDS ROM (`nds/project-bifrost.nds`, `calico` PXI + RTC) and standalone 3DS 400×240 harness (`ctr_harness/ctr_harness.3dsx`) in Ubuntu 24.04 WSL `devkitPro`.
- [x] **Stage 1 (`[B]` / Default — Local DS 3D Preview)**: **PASSED** on real New 3DS (cube + orbiting pyramid animate at 60 Hz via `REG_GXFIFO`).
- [x] **Stage 2 (`[A]` + `[SELECT]` — Embedded ARM11 `RTCom` & Live `PEEK32` Debugger)**: **PASSED** on real New 3DS:
  - 240/252-byte Thumb-1 plugin embedded at live zero-inner-caller cave `0x00100620..0x0010071B` (file `0x0031F660`), N3DS `RTCom` `[0x0031F63C]` = `0x00100621`.
  - `ARM11 RPC: ON 0xB1 M1`, RW state verified at `0x00202000` (`g_call_count` incrementing, e.g. `0x00000833`), `0x00100540 = 0x4646B4FF`, `0x00100620 = 0x4C30B5F0`.
  - Multi-step `PEEK32` (`0x40`) reads live 32-bit ARM11 memory on the Bottom Screen.
- [x] **Stage 3 (`[X]` — `VRAM_A` → `LGYFB1` 15-bit Data Tunnel)**: **PASSED** on real New 3DS:
  - Verified exact 3DS VRAM capture address **`0x1F3A8180`** (Bank B `0x1F300000..0x1F4FD800`), format **32-bit `RGBA8` (`0xRRGGBBAA` LE, White = `0xFBFBFBFF`)**, **8×8 Morton Z-order** (`+0` White, `+4` Red, `+16` Green, Tile 1 at `+0x100`).
  - Bottom Screen confirmed **`LGYFB1: S=1 T=1 B=1`** (sync bar + Morton tiling + exact **`0x31524642` `'BFR1'`** magic decoded live on ARM11).
- [x] **Stage 4a & 4b (`[X]` + `[L/R]` — Native 400×240 / 320×240 Rendering Inside `TwlBg`)**: **WORKING** on real New 3DS:
  - Boot-time 32 KB ARM11 C renderer space at **`0x0012F000`** (stored in unused `.rodata` `0x00394000`, copied + flushed via 48 B Thumb-1 helper at `0x00302728` calling `svc 0x7A`, hooked at `0x00300166`), keeping the `0x00100620` `RTCom` + `PEEK32` debugger active.
  - Hooked `TwlBg_n3ds` `nngxSwapBuffers` at **`0x00106090`** (post-`nngxWaitCmdlistDone`, pre-`PDC0`/`PDC1` flip), leaving Bottom Screen (`screen != 0`) untouched.
  - Full 8×8 Morton Z-order `RGBA8` `BFR1` + CRC-16 decoder (`bifrost_decode_morton_rgba8_frame`) reading active `LGYFB1` double-buffer VA `*(u32*)0x0012A5FC` (fallback `0x1F3A8180`), with 6-frame hold hysteresis and VBlank-timed `VRAM_A` encoding.
  - Linked `common/src/bifrost_gxfifo.c` into freestanding `arm11_renderer.bin` (initially CPU rasterizer 10,348 B, upgraded to hardware PICA200 below), rendering the live spinning cube + orbiting pyramid at sharp native **400×240** (15:9) / **320×240** (4:3).
  - Fixed `nds/arm9/source/main.c` `PEEK32` UX annoyance (`!s_peek_started` guard) and added Stage 4 telemetry presets (`0x00202040..0x00202054`).
- [x] **Stage 4c (`[X]` + `[L/R]` — Hardware DMP PICA200 GPU Rendering Inside `TwlBg_n3ds`)**: **WORKING** on real New 3DS:
  - Replaced Stage 4b CPU rasterizer with a raw DMP PICA200 pipeline (`10,124 / 32,768 B`, `.text` only, zero `.data`/`.bss`/undefined symbols) using `TwlBg_n3ds`'s inner GX wrappers (`0x001093DD`, `0x0010C2FD`, `0x0010C339`, `0x0010C391`) and dedicated VRAM Bank A buffers (`0x1F200000` Color, `0x1F260000` Depth, `0x1F2C0000` VBO, `0x1F2E0000` CmdList).
  - Replaced stuck MMIO polling (`REG_P3D_CNT`) with `TwlBg`'s IRQ-cleared GX busy bitmask (`0x0012BF8C`: bit 0 `PSC`, bit 4 `PPF`, bit 5 `P3D`).
  - Hardware-verified fixes: eliminated all vertical L1 D-cache slits, fixed Z-buffer sign (`0.5f * rz - 0.5f * rw` for `GPU_GEQUAL`), fixed `VIEWPORT_INVW`/`INVH` (`<< 1u`), and added tile-row-aligned 4:3 pillarbox navy `GX_MemoryFill` (`+0x9600..+0x54600`). Shapes, smooth Gouraud shading, Z-sorting, and 4:3 aspect ratio all display properly on real New 3DS.

---

## Immediate Next Steps — Stage 4c Diagnostics & Phase 3 Prep

- [x] **Live Debug & Iteration Tools in NDS ROM**:
  - Auto-polled Bottom-Screen ARM11 telemetry dashboard (`A11 FPS`, `CRC %`, `tri_count`, `bfr1_status`, `swap_frames`, and per-stage `PSC`/`P3D`/`PPF` GPU wait spin counts at `0x00202078..0x00202080`).
  - Interactive D-Pad test scene switcher (`[LEFT/RIGHT]`): `Cube+Pyramid`, `3x3 Stress Grid`, and `Aspect Framing` (4:3 vs 15:9 corner markers).
  - Custom 32×32 4bpp transparent NDS banner icon (`nds/icon.bmp`) generated from frame 0 of `docs/assets/bifrost.gif` via `tools/gen_nds_icon.py`.
- [x] **Diagnose & Fix Stage 4c Flicker, Crash & Texture Support on Physical New 3DS**:
  - Verified all 5 scenes (including all 7 DS texture formats on Scene 4 `Textured Gallery` and Scene 5 `Lit Showcase`) in Azahar (`ctr_harness.3dsx`) and on **physical New 3DS** inside `TwlBg_n3ds_bifrost.cxi` (`PSC=5266`, `P3D=8273`, `PPF=7259`, all 4 LEDs green).
  - Eliminated the `RTCom` `PEEK32` (`0xEEEEEEEE`) ARM11 crash with a 12-byte bounds + alignment guard in `arm11_plugin/src/plugin.s` (`252 / 252 B` exact fit) and strict step-4 echo verification in `nds/arm7/source/main.c` (zero crashes past `rx=1550+`).
  - Eliminated `LGYFB1` raw-data flickering and raised `CRC` from `56–72%` → **`97–100%`** (Scenes 1 & 4) / **`91–99%`** (Scene 5) by calling `TwlBg_n3ds`'s built-in `svc 0x52` (`svcInvalidateProcessDataCache` at `0x001127F9`) before decoding `BFR1`.
  - Measured exact `TwlBg_n3ds` `ExpHeap` free bounds on hardware: **Bank A `0x1F1F5A10..0x1F300000` (`1,065.5 KB`)**, **Bank B `0x1F428210..0x1F4FD800` (`853.5 KB`)**.
  - Added `[START]` `G0..G3` stage gate, 4 Top-Screen LEDs, peak spin telemetry, atomic sync-bar-last `VRAM_A` DMA, 0-indexed HUD wrapping fix, and made `TwlBg_n3ds_bifrost.cxi` the default in `tools/deploy_sd.py`.
- [x] **Step 1 — Optimize `svc 0x52` & Formally Reserve MKDS-Scale VRAM (`ExpHeap::Alloc`)**:
  - Added `bifrost_peek_morton_rgba8_header()` and two-step exact-size `svc 0x52` invalidation (`0x2000` header band + exact payload bands); hardware confirmed `CRC` mostly locked at `100%` (`97–100%`) across Scenes `1`, `4`, and `5`.
  - Replaced hardcoded VRAM VAs with formal one-time `TwlBg_n3ds` `ExpHeap::Alloc` (`0x0011045D`, `align = 0x80`) calls: **Bank A** (`375 KB` Color RB, `375 KB` Depth RB, `32 KB` CmdList, `240 KB` TexPool stepping down to `192/128/64 KB`) and **Bank B** (`512 KB` VBO = `14,560` verts / **`4,853` tris** stepping down to `384/256 KB`, leaving **`~341 KB` officially free for `HOME` menu**).
  - Hardware-verified `HOME` open/resume works repeatedly with zero freezes (`arm11_renderer.bin` = **`20,876 / 32,768 B`**, `.text`-only, zero `.data`/`.bss`/undef).
- [x] **Step 2 — Unblock `loki.nds` (Patched *Mario Kart DS*) White-Screen Boot Hang & ARM9 Heap Collision**:
  - `Hi-Heap guard` (`0x0200F148`: `0x023E0000` → `0x023DF000` in `tools/patch_nds_bifrost.py`) prevented `nds-bootstrap v2.4.2`'s `patchHiHeapPointer()` from expanding MKDS's main heap over `0x02400000..0x025C2000`.
  - Hardware-verified on physical New 3DS (DSi mode + 133 MHz TWL): zero ARM9 crash; `loki.nds` boots into the MKDS demo race at native 3DS 240p with moving 3D kart shadows.
- [x] **Stage A — ARM11 PICA200 Freeze Fix & 6-LED Diagnostics (`16a2cfc`)**:
  - Fixed mid-frame `BifrostPicaTexCache` reset (`vram_va = 0` → `PA = 0xF9000000`), expanded command list to `64 KB` (`16,384` words, guaranteed `GPUREG_FINALIZE`), added bounded eviction + orphan-chunk skip in `BifrostDlCache`, and enabled the 6-LED overlay on `loki.nds`. Hardware-verified: **10+ min zero crashes** on physical New 3DS.
- [x] **Stage B — 180° Projection Orientation Fix & `LGYFB1` Tunnel Integrity**:
  - Fixed `load_pica_tilted_projection()` (`+ry, -rx`, matching `citro3d` `<Mtx_PerspTilt>`), added consecutive `frame_id` dedup, cached `96 KB` `vram_stage` in `nds_capture`, `REG_MASTER_BRIGHT_A`/Forced-Blank clearing, VBlank/scanline-safe publication, 2-VBlank burst hold, and rotating DL/Palette/Texture trickle.
  - Hardware-verified on physical New 3DS: **first right-side-up, full-color textured *Mario Kart DS* at native 400×240 (`LED 0, 1, 2, 4, 5` solid green from race start)**.
- [x] **Stage C — Texture V-Flip, Dual-Bank `432 KB` TexPool & True LRU DL Cache**:
  - Flipped `dy = (height - 1u) - y` in `bifrost_tex_swizzle_pica16()` (fixes upside-down textures/faces), upgraded `BifrostDlCache` to true LRU (`last_used` updated on `CALL_DL`), and expanded texture pool to **`432 KB`** (`240 KB` Bank A + `192 KB` Bank B spill pool, keeping proven `RGBA8` Color RB after `IN=RGB565 -> OUT=RGB8` `DisplayTransfer` stalled `GX_BUSY_PPF`).
  - Hardware-verified on physical New 3DS: small MKDS course renders right-side up with properly oriented, stable textures (`LED 0, 1, 2, 4, 5` solid green), and **`HOME` menu open/resume works cleanly** (`~149.5 KB` Bank B free). *(Larger courses exceeding `432 KB` still stream slowly / fall back to shaded white — follow-up after Stage D.)*
- [x] **Stage D.1 — ARM32 Hardware VFPv2 & `GXFIFO` Hot-Loop Cleanup**:
  - Reciprocal UV LUT, `n % 3u` removal, 256-byte GX opcode LUT, NOP early-break, and ARM32 + Hardware VFPv2 (`-mfpu=vfp -mfloat-abi=softfp -O2`) on `bifrost_gxfifo.o`/`bifrost_protocol.o`/`bifrost_texture.o` (`210` VFPv2 compute insns, `25,468 / 32,768 B`). Hardware-verified smoother with zero crashes, still `< 30 FPS` (`LED 3` mostly blue).
- [x] **Cooperative Wall-Clock Time-Slicing Pipeline & DS-VBlank Deadline Anchor (Scroll-Free MKDS Milestone)**:
  - Documented `TwlBg_n3ds` internals in [docs/twlbg_n3ds_ref.c](docs/twlbg_n3ds_ref.c) and hardware-verified on physical New 3DS (`268 MHz` Core 0, `ClkTick = 0x009B4576`): `bifrost_swap_hook` (`0x00106090`) has a `2.5 ms` scroll-free ceiling (`SwPeak = 0.57 ms` on `project-bifrost.nds` Scene 5 after unrolling 8-px Morton unpack, header-only dup skip, deferred `CRC-16`/packet ingest, and 1-flush LEDs), while `TwlBg`'s post-frame callback (`0x00127324` via `0x00103EEC` @ `0x00111E86`, guarded via `cur_cb != self_cb`) runs *after* `0x00106480` (`PDC0`+`PDC1` 3DS LCD VSync wait).
  - Upgraded cooperative slicing (`30,316 / 32,768 B`, `11/11` host tests) with pointer-free 3-level mid-`CALL_DL` yielding (every 32 cmds), cooperative 8-row-band texture decode+swizzle in `16 KB` cached AXI WRAM (`0x002FB000`), single-pass ARM32 `-O2` DL compaction, chunk/record-stepped packet ingestion, and **DS-VBlank deadline anchoring** via `TwlBg`'s exact `LGYFB` wakeup tick (`*(u32*)0x0012A4B8`: `14.0 ms` soft / `11.0 ms` heavy cutoff) + non-consuming `svc 0x24` (`0x00110A88`) sticky `lgyfb_event` poll (`*(u32*)(*(u32*)0x0012A4B4)`).
  - **Hardware result (`loki.nds` Desert Hills vs. 7 CPUs + 5+ min attract demo)**: Completed a full 8-kart race plus 5+ minutes of continuous courses (**~8+ min = 3+ full DS/3DS VSync beat cycles**) with **ZERO vertical scrolls, ZERO `NO_SYNC` desyncs, ZERO crashes, full 60 FPS DS gameplay, and working `HOME` suspend/resume**.
- [x] **Stage D.2a — Compact `24 B` Vertices, Per-4KB-Block Dirty Texture Tracking & `560 KB` Dual-Bank TexPool**:
  - Compacted `BifrostTriVertex` `36 B → 24 B` (`uint8_t rgba[4]` + `1/255` scaling in `ctr_harness/source/vshader.v.pica`, `GPUREG_ATTRIBBUFFERS_FORMAT_LOW = 0x000007DB`, stride `24`), shrinking Bank B VBO `512 KB → 384 KB` while *increasing* max triangle capacity `4,853 → 5,461` tris and expanding dual-bank `TexPool` **`432 KB → 560 KB`** (`240 KB` Bank A + `320 KB` Bank B, `~149.5 KB` Bank B still free for `HOME`).
  - Replaced global `tex_gen`/`pltt_gen` cache wipes with per-4KB-block dirty overlap invalidation (`bifrost_tex_overlaps_dirty` / `bifrost_tex_clear_dirty`), cooperative 8-row-band in-place dirty refresh, best-fit stale-slot reuse (`> 4` frames old), cached `inv_tex_w`/`inv_tex_h`, and `GX_CMD_NORMAL` `light_mask != 0` early-out (`arm11_renderer.bin` = **`32,440 / 32,768 B`**, `11/11` host tests PASS).
  - **Hardware result (physical New 3DS)**: `project-bifrost.nds` hits **solid 60 FPS + 100% CRC** across all 5 scenes (`CbPeak = 1.85 ms`, `SwPeak = 0.57 ms`, `SpanPk = 13.76 ms`). `loki.nds` (*Mario Kart DS*) is **playable on Top Screen for the first time** (~15 FPS Desert Hills vs. 7 CPUs, ~30 FPS Baby Park), Mario & 2D textures load cleanly, steady-state `LED 3` Purple texture thrash is eliminated, zero scrolls/desyncs, and `HOME` works cleanly.
- [x] **Eliminate 9–11 Frame `DL_DEF` (`Black`) & `DRAW` (`Cyan`) Pre-VBlank Stall (`loki.nds`)**:
  - Added color-coded pre-stage skip/yield probe on `LED 3` (`Red` = `>=14.5ms` soft deadline, `Green` = `lgyfb_ready_now()`, `Black` = packet ingest yield, `Cyan` = `DRAW` DS-deadline yield, `Yellow` = `DRAW` callback-guard yield) and Black/White 60 Hz frame toggle on `LED 6`.
  - Hardware slow-mo on MKDS Character Select proved the ~9–11 frame freeze was **`Black x9..11`** (`BIFROST_PKT_DL_DEF` trickle packets refusing to run inside the overly conservative `11.00 ms` `DS_FRAME_HEAVY_DEADLINE_TICKS` window and blocking all rendering), plus `Cyan` (`PIPE_STAGE_DRAW` blocked at `11.00 ms`).
  - Moved `BIFROST_PKT_DL_DEF` to `DS_FRAME_SOFT_DEADLINE_TICKS` (`14.50 ms`) and split `PIPE_STAGE_DRAW` DS cutoffs by vertex count (`13.50 ms` `<= 1,024` verts, `12.80 ms` `> 1,024` verts). **Hardware-verified on physical New 3DS**: `Black x9..11` freeze eliminated, hitch drastically reduced to brief `Red` (`>= 14.50 ms`) safety-net skips, zero scrolls/desyncs (`32,424 / 32,768 B`).
- [x] **Code-Size Headroom Expansion (`32 KB → 64 KB`, `0x0012F000..0x0013EFFF`)**:
  - Audited `TwlBg_n3ds.cxi` boot mapping (`0x00100000..0x0017FFFF` 512 KB bank, dead SDK `0x0012E160` stubs, `.rodata` `0x00394000..0x003A3FFF` 167 KB below `0x003CDE88`), updated `MAX_BYTES` / `STAGE4_MAX_BYTES` to `65,536 B`, and **hardware-verified** on physical New 3DS with a temporary full-64 KB execution + tail-literal probe in the final page (`0x0013EE00..0x0013EFFC`, `ClkTick = 0x649A7BC1`, `HOME` + `loki.nds` working cleanly; `33,112 B` spare at `32,424 / 65,536 B`).
- [x] **Eliminate Periodic `RED` Late-VSync Framelag (`0x00103E18` Pre-VSync Render Slice Hook) & Core-0 `svcSleepThread(0LL)` Micro-Yield Scroll Fix**:
  - Reproduced deterministically on `project-bifrost.nds` Scene 5/5 + `START` (`4,116 B` 2-band `BUNDLE` → `57 FPS`, `55% CRC`, 19-frame `Red x2 → Blue → Red x6 → Black → Blue → Black → Blue x7` loop) and traced via `TwlBg_n3ds` disassembly (`0x00103D10..0x00103E2E`, `0x00106480`, `0x001093AC`): missing a nearby 3DS LCD VSync edge caused `0x00106480` to spin-sleep via `svcSleepThread(0)` for `+16.71 ms` while `0x00127324` woke past `14.5 ms` (`RED`) with `0 ms` left and `rx_staged = 1` stuck.
  - Hooked `0x00103E18` (`blx 0x0012F004`, after `0x001054DC` `LGYFB` service + `0x00103DF2` `svcClearEvent`) via a 16-byte ARM32 dual-entry vector table at `0x0012F000`, snapshotting `PDC0`/`PDC1` counters (`0x0012CB90`/`94`) first at `t ≈ 2.2 ms` and running our primary `4.0 ms` cooperative slice *inside* the VSync wait.
  - Eliminated the minor Desert Hills vertical scroll **without sacrificing any slice budget**: added `yield_core0()` (`0x001088D1` → `svcSleepThread(0LL)`) inside `wait_gx_bit_clear(GX_BUSY_PSC / GX_BUSY_P3D)` (every 256 spins) and CPU slice checkpoints (`pipe_should_yield`, `step_ingest_staged_packet`, post-CRC, `PIPE_STAGE_TEX` bands, cmdlist batch loop, `bifrost_vsync_hook` entry) so `TwlBg`'s single-core `LGYFB`/`PDC`/`GX` worker threads are never starved across DS Scanline 0 (`t = 4.51 ms`) (`32,920 / 65,536 B`). **Hardware-verified on physical New 3DS**: **zero framelag, zero scrolls/desyncs, fast texture loading, and higher performance** across both `project-bifrost.nds` and `loki.nds` (Desert Hills vs. 7 CPUs)!
- [x] **Stage D.3a — `bifrost_gxfifo.c` ARM32/VFPv2 Hot-Path Overhaul (Hardware-Verified Playable Milestone)**:
  - Cache-hot `BifrostGxState` layout (`4,328 / 8,192 B`, hot vertex/lighting fields within `+512 B` for `[r0, #imm]` VFPv2 addressing), hot/cold command split (`execute_cmd_fast` `push {lr}` only vs. `noinline` `execute_slow_cmd`), register-passed `BifrostEmitCtx`, inlined `emit_tri_fast` + latched `active_batch`, lazy model-space lighting (`light_md/mh`) + 255-scaled pre-baked material products + `mat_spe == 0` fast path, specialized `MTX_SCALE`/`TRANS`/`MULT_4x3`/`3x3`, folded `TEXCOORD` UV normalization, packed 32-bit `cur_rgba`, and branchless 10-bit sign extension (`34,960 / 65,536 B`, `12/12` host tests + live `melonDS` Delfino Square verified).
  - **Hardware result on physical New 3DS**: `project-bifrost.nds` Scene 5 = **`60 FPS`, `100% CRC`**; `loki.nds` (*Mario Kart DS*) jumped to **~30 FPS on Desert Hills vs. 7 CPUs** and **~60 FPS on Baby Park Time Trial** with zero scrolls and zero framelag!
- [ ] **Immediate Next — Stage D.3b (Rigid `CALL_DL` GPU `MVP` Offload) & Faster Initial Texture Load**:
  - **Stage D.3b**: Pre-decode static `NSBMD` display-list meshes into cached PICA200 VRAM VBO chunks (or stream raw local-space vertices + `MVP` uniform per `CALL_DL` in `ctr_harness/source/vshader.v.pica`) so PICA200's vertex shader performs the `4×4` ModelView+Projection transform on GPU instead of ARM11 CPU — targeting ~45–60 FPS even on heavy 8-kart courses like Desert Hills.
  - **Faster initial course texture streaming**: Reduce post-start texture warm-up delay on heavy courses (e.g. avoid dropping back-to-back `64 KB` burst packets while `ps->ingest_active` is busy, or allow `64 KB → 90 KB` `VRAM_A` bursts / optional ARM11-ready handshake).
- [ ] **Later Polish — Stage D.2b (`POLYGON_ATTR` Mode 3 `D24S8` Stencil Shadow Projection Fix)**:
  - Deferred until after Stage D.3 & `RED` skip polish: implement true 2-pass `D24S8` stencil shadow volumes for DS `GX_POLYATTR_MODE_SHADOW` (mode `3`: pass 1 `poly_id == 0` stencil mask without color/depth write; pass 2 `poly_id != 0` draw where stencil matches and clear stencil — fixing MKDS's stretched cylinder kart shadows in both `arm11_renderer/src/stage4_renderer.c` and `pc_previewer/`).
- [ ] **Skip Redundant Top-Screen DMPGL Upscale (`0x00103D66`) — Candidate for `RED` Skip / Last Resort**:
  - Bypass `TwlBg`'s Top-Screen DMPGL draw (keeping Bottom Screen `0x00103D82` intact) while Bifröst is active to reclaim `~1 ms` inside VBlank on both O3DS and N3DS.
3. **Known Issues / Deferred Hardware Bugs**:
   - **CPU-bound `PIPE_STAGE_GXFIFO` on heavy 8-kart courses (~30 FPS Desert Hills / ~60 FPS Baby Park after Stage D.3a)**: Stage D.3a roughly doubled MKDS framerate on ARM11 CPU; Stage D.3b offloads static `NSBMD` ModelView transforms to the PICA200 vertex shader for 60 FPS headroom on heavy courses.
   - **Sleep mode (closing lid) stays black on wake (`loki.nds`)**: Deferred until after core MKDS visual & FPS milestones.
   - **Random non-fatal Top-Screen freeze / stuck `CRC_MISMATCH` on rapid scene switching + `[SELECT]`**: Hard to reproduce; Top-Screen LEDs display `Green, Red, Green, Green` (GX wait healthy, `BFR1` stuck in `CRC_MISMATCH`), then immediately switch to a black screen with a single row of `VRAM_A` data/junk pixels; recovers immediately on pressing `HOME` and resuming. Suspected `LGYFB1` / `VRAM_A` VBlank phase lock or `RTCom` stall interfering with `LGYFB1` read timing — deferred until after `loki.nds` bring-up.
   - **Occasional bottom-screen text wrap on rapid `[SELECT]`** (recovers in <1s).
   - **`TWL_FIRM` `svcCreateThread` freeze & Event `ResourceLimit` (`0xC8601801`) — Last Resort**: `TwlBg_n3ds`'s Event quota is full at boot (`svcCreateEvent` → `0xC8601801` `RD_LIMIT_REACHED`), and calling `svcCreateThread` (`0x00118844`) during live DS execution immediately hard-froze `TwlBg` (even with `proc_id = -2`, `prio = 0x3E`, stack `0x002FE000`). **Last resort only** if cooperative single-core time-slicing ever gets stuck: investigate `TWL_FIRM` Kernel11 TLS/stack allocation after FCRAM handoff to `LGY`, or a Luma3DS IPS/BPS patch to `TWL_FIRM` Kernel11 to raise hardcoded Event/Thread `ResourceLimit` quotas (note: firmware-version-specific maintenance burden, and Old 3DS remains single-core Core 0 regardless).
   - **Optional New 3DS `TwlBg_n3ds.cxi` ExHeader experiments (unverified on `TWL_FIRM`)**: Test patching `Flag1 = 0x03` (`804 MHz + L2 cache` vs. hardware-verified 268 MHz default, `ClkTick = 0x009B4576`) and `Flag0 = 0x0C` (`AffinityMask = 0b11` to check Core 1 availability under `TWL_FIRM`) if we later want extra N3DS-only headroom.
4. **Port Confirmed Inner Hook to Old 3DS (`dumps/TwlBg.cxi`)**:
   - Match the equivalent `RTCom` (`0x0031F328`), boot helper, and `nngxSwapBuffers` Top-Screen hook offsets in O3DS (deferred until after `loki.nds` bring-up).

---

## Broader Project Roadmap

### Phase 3 — Textures, Hardware Lighting & Top-Screen 2D HUD
- [ ] **Fast-Iteration PC Previewer & PICA200 Emulator Loop**:
  - [x] Added zero-dependency C99 + OpenGL 1.1 400×240 PC previewer (`pc_previewer/`) linked directly against portable `common/` (`bifrost_protocol`, `bifrost_gxfifo`, `bifrost_demo_scene`), building cleanly on both Windows MinGW (`Win32/WGL`) and WSL/Linux (`X11/GLX`), with live Morton `RGBA8` / direct `RGB555` decoding, 15:9/4:3/stretch toggle, 3-scene switcher, raw `VRAM_A` viewer, `--vram-file`, `--tcp <port>` Phase 4 melonDS framing, and `--dump-ppm` capture.
  - [ ] Use `ctr_harness/ctr_harness.3dsx` in a 3DS emulator (Azahar/Citra) to validate PICA200 shaders, texture swizzling, and `TexEnv` configs before porting raw register writes into `arm11_renderer/src/stage4_renderer.c` and verifying on real New 3DS hardware.
- [ ] **Texture & Palette Streaming (`BIFROST_PKT_TEX_DELTA` `0x02` & `BIFROST_PKT_BUNDLE` `0x05`)**:
  - [x] Implemented portable freestanding `common/include/bifrost_texture.h` & `common/src/bifrost_texture.c` (4 KB block differ with `CLEAR` chunks, `BIFROST_PKT_BUNDLE` sub-packet framing, generation-tracked dirty bitmasks, and exact DS decoders for **all 7 active formats**: `A3I5`, `4COLOR` 2bpp with `<< 3` palette base, `16COLOR` 4bpp, `256COLOR` 8bpp, `4x4` compressed modes `0..3` + Slot 1 indexing, `A5I3`, `DIRECT16`).
  - [x] Added `bifrost_gx_execute_batched()`, UV normalization, TexCoord matrix mode 1, `"Textured Gallery"` demo scene (3,384 B bundle over `LGYFB1`), unit tests, and 64-entry LRU cached OpenGL texture rendering in `pc_previewer/` (`[T]` textures, `[F]` nearest/linear).
  - [ ] Track dirty 4 KB blocks on ARM9 for commercial games (Phase 4), and port cached PICA200 `RGBA5551` / `RGBA4` / `ETC1A4` texture upload into `ctr_harness` + `arm11_renderer/src/stage4_renderer.c` (~2.5–3.0 MB free 3DS VRAM).
- [x] **DS Hardware Lighting, `VECTOR` Matrix Stack & `POLYGON_ATTR` (Portable `common/` + `pc_previewer/`)**:
  - Implemented `GX_MTX_MODE_POS_VECTOR` 32-deep 3×3 `vec_stack` (leaving `vec_curr` untouched on `MTX_SCALE`/`MTX_TRANS`), `NORMAL`, `DIF_AMB`, `SPE_EMI`, `LIGHT_VECTOR`, `LIGHT_COLOR`, `SHININESS` (zero `libm` calls, `sizeof(BifrostGxState) = 4,048 B`), UV transform modes `2` (`NORMAL`) & `3` (`VERTEX`), and `POLYGON_ATTR` latching across `BEGIN_VTXS` (front/back culling, `alpha=0` wireframe, `alpha=1..30` translucency + depth-write bit 11, depth-equal bit 14, decal/modulate).
  - Added `"Lit Showcase"` (`--scene 4`, 433 words, 4,116 B bundle), unit tests, and full `POLYGON_ATTR` GL state in `pc_previewer/`. *(Fog & toon/shadow modes + porting batch/texture/state rendering into `arm11_renderer/src/stage4_renderer.c` remain for hardware bring-up.)*
- [ ] **Top-Screen 2D HUD Overlay (`BIFROST_PKT_OAM_HUD` `0x03`)**:
  - Mirror Engine A's 1 KB `OAM`, 1 KB 2D palettes, 2D BG scroll/control registers, and dirty HUD tile deltas (~2–4 KB/frame) across `LGYFB1` so `TwlBg` composites crisp 2D UI over the 400×240 3D scene.

### Phase 4 — First Commercial Game Target: *Mario Kart DS*
- [x] **melonDS `VRAM_A` Bridge for PC Bring-Up**:
  - Pinned upstream `melonDS 1.1` (`b86390e`) auto-cloned into gitignored `external/melonDS` via `tools/build_melonds.sh` (`make melonds`; gitignored because `project-bifrost` uses SHA-256 object format while upstream melonDS uses SHA-1).
  - Readable bridge source in `tools/melonds_bridge/bifrost_bridge.{h,cpp}` + minimal hook patch `tools/melonds_bifrost_bridge.patch` calling `bifrost_bridge_on_frame(GPU2D_A.DispCnt, VRAM_A)` from `GPU::FinishFrame()`.
  - Upgraded `nds/arm9/source/main.c` to stream `BIFROST_PKT_BUNDLE` (`TEX_DELTA` + `GXFIFO`) for Scenes 4 & 5 (`Textured Gallery`, `Lit Showcase`), keeping Scenes `0..2` on `BIFROST_PKT_GXFIFO` (`0x01`).
- [x] **Extended RAM (`0x02400000`, 16 MB TWL / `BIFROST_EXT_RAM=1`) ARM9 Capture Runtime (`nds_capture/`)**:
  - Freestanding **`9,392 / 16,384 B`** (`.text`-only, zero `.data`/`.bss`/undef) runtime linked at `0x02400000` (`0x02400000..0x025C2000`, relocated from `0x02800000` to avoid colliding with `nds-bootstrap v2.4.2` `ROM_LOCATION_DSIMODE` at `0x0C800000` / `0x02800000+` while keeping **760 KB headroom** below `0x02680000`!), with `BIFROST_EXT_RAM=1` toggle in patched `melonDS 1.1` (`src/NDS.cpp` sets `ARM9ClockShift = 2; MainRAMMask = 0xFFFFFF;` in DS mode).
  - Features O(dirty) 4 KB block bitmasks for Texture (`<= 512 KB`) and Palette (`<= 96 KB`) VRAM, palette-first burst sync (`dirty_blocks >= 4` sends full `TEX_DELTA`-only frames so 100% of palettes + textures sync in ~4 frames), zero-copy `BIFROST_PKT_GXFIFO` (`0x01`) fast path, and tear-free direct-to-`VRAM_A` encoding (sync bar committed last).
- [x] **Automated `NitroSDK` Signature Analyzer & Patcher (`tools/patch_nds_bifrost.py`)**:
  - Auto-discovers CP15 MPU Region 1 literals (`0x02000B1C` in `_start` & `0x0200F208` in `OS_Init()` → `0x0200002F` 16 MB), ITCM AutoLoad hooks (`NNS_G3dGeSendDL`, `NNS_G3dGeBufferOP_N`), `MI_CpuSend32`, `G3_MultMtx*`/`G3_LoadMtx*`, `GX_LoadTex`/`GX_LoadTexPltt`/`GX_EndLoadTex`, and **304 inline ARM `0x04000400..0x04000580` `STR` sites** (`15,868 / 49,152 B` CPSR-preserving trampolines).
  - Relocates uncompressed ARM9 + stub + runtime + trampolines into *Mario Kart DS*'s unused `0xFF` tail (`0x1860E00`), keeping exact 32 MB (`33,554,432` B) ROM size and valid header CRC-16.
  - Verified live textured 400×240 (15:9) and 320×240 (4:3) *Mario Kart DS* streaming via `melonDS 1.1` → `pc_previewer` (with per-frame TCP burst drain fix) at locked **~30 GAME FPS** (65/65 CRC-16 OK, zero dropped palettes/torn frames; `<= 25 KB` frames already fit in 1 VBlank = 60 FPS).
- [ ] **Optional DSi BIOS/NAND TWL-Mode Verification**:
  - Dump TWL NAND/BIOS from modded New 3DS (via GodMode9) to validate native `melonDS` DSi mode alongside `BIFROST_EXT_RAM=1`.
- [x] **Phase 4b — Static `NSBMD` Display-List Caching (`BIFROST_PKT_DL_DEF` `0x06` + `GX_CMD_BIFROST_CALL_DL` `0xFE`)**:
  - Added freestanding zero-`malloc` `BifrostDlCache` (`common/include/bifrost_dl_cache.h`, `common/src/bifrost_dl_cache.c`: 256 slots, 512 KB flat arena with in-place compaction, multi-chunk assembly, `CLEAR_ALL`) and virtual `GX_CMD_BIFROST_CALL_DL` (`0xFE`, recursion depth guard `< 2`) inside `bifrost_gxfifo.c` (`sizeof(BifrostGxState) = 4,112 B` unchanged).
  - Upgraded `nds_capture/` (`9,392 / 16,384 B`, `.text`-only, zero `.data`/`.bss`/undef) with a 256-slot hash/LRU sender cache + 384 KB staging buffer, priority scheduling (`TEX_DELTA` burst → `DL_DEF` burst/inline → 8-frame background trickle / zero-copy `GXFIFO` `0x01`), and wired `pc_previewer/` + host test suite #8 (**8/8 PASS**).
  - **Measured *Mario Kart DS* results** (`melonDS 1.1` → `pc_previewer`): steady-state payload dropped from `64,000 B` (truncated!) → **`median = 6,432 B` (`avg = 6,032 B`, `p95 = 7,952 B`, `max = 17,024 B`)**, live frame rate jumped from `29.6 FPS` → **`58.49 GAME FPS` (`640 / 642` VBlanks, `80/80` CRC-16 OK)**, and full untruncated 8-kart geometry (`tris=4715`, `batches=66`, `tex_cache=53`, `dl=62`) renders cleanly in both 400×240 (15:9, showing extra FOV on Peach & Waluigi) and 320×240 (4:3).
- [x] **Port Phase 3 + Phase 4b into New 3DS `arm11_renderer` & `ctr_harness`**:
  - Added freestanding `bifrost_tex_swizzle_pica16()` (`GPU_RGBA5551` & `GPU_RGBA4` 8×8 Morton Z-order) in `common/src/bifrost_texture.c`, upgraded `ctr_harness/source/vshader.v.pica` to 3 attributes (`pos`, `color`, `texcoord0`) and `ctr_harness` to `BifrostTriVertex` directly.
  - Upgraded `arm11_renderer/src/stage4_renderer.c` (**`19,980 / 32,768 B`**, `12,788 B` spare, `.text`-only, zero `.data`/`.bss`/undef) with 64 KB packet buffers, 16,384-vert zero-copy VRAM VBO (`5,461` tris), `BifrostTexMemory` + 384 KB `BifrostDlCache` in free VRAM Bank B top (`0x1F500000..0x1F5FAFFF`), 512 KB 16-bit Morton PICA200 texture pool in Bank A (`0x1F120000`), pre-clear decode scratch reusing `PICA_DEPTH_VA`, `BUNDLE`/`TEX_DELTA`/`DL_DEF` decoding, lazy per-batch projection + `POLYGON_ATTR` (culling, depth func/write, alpha test, blend) + `TEXUNIT0` + `TexEnv0` (`MODULATE`/`DECAL`).
  - Rebuilt, BLZ-verified, deployed, and **hardware-verified on physical New 3DS** across all 5 scenes (`G0..G3`, all 7 DS texture formats, `97–100%` CRC, zero crashes).
  - *(Remaining Phase 3/4 items: real New 3DS hardware bring-up of `loki.nds` / MKDS, and `BIFROST_PKT_OAM_HUD` 2D HUD overlay — deferred/community-friendly.)*
- [ ] **Phase 4c — Remaining MKDS & Real-Hardware Integration**:
  - [x] Verified `nds-bootstrap v2.4.2` DSi-mode RAM map (`retail/common/include/locations.h`, `hook_arm9.c`, `main.arm7.c`): relocated `nds_capture` from `0x02800000` → **`0x02400000..0x025C2000`** (760 KB clear of `0x02680000..0x027FFFFF` cardengine/tables and clear of `0x0C800000` / `0x02800000+` ROM cache; verified `478/480` VBlanks, `6,432 B` median, `30/30` CRC-16 OK). *Requires TWiLight Menu++ per-game `Run in: DSi mode` + `ARM9 CPU Speed: 133 MHz (TWL)`.*
  - [ ] **Dynamic `nds-bootstrap` Integration (Clean Patch/Fork + CI Rebase)**: Maintain the NitroSDK signature scanner + `bifrost_capture.bin` loader as a small, clean patchset/fork on top of upstream `DS-Homebrew/nds-bootstrap` (with CI auto-rebasing on upstream releases, explicit `0x02400000` reservation in `locations.h`, and a `BIFROST = 1` toggle in `nds-bootstrap.ini` / TWiLight Menu++) so commercial `.nds` ROMs work on-the-fly without PC pre-patching.
  - Pair with existing 15:9 widescreen frustum-culling cheat patch for full un-cropped 400×240 racing.
  - Reference for future game-specific patches (once patch architecture is designed): [RonyxDumb/mkds](https://github.com/RonyxDumb/mkds) decompilation project.
  - **Known MKDS Polish Items (Deferred)**:
    - *Stretched cylinder kart shadows*: Implement DS `GX_POLYATTR_MODE_SHADOW` (mode `3`) stencil shadow volumes in `pc_previewer` / PICA200 (currently drawn as ordinary modulated geometry instead of stencil-masked ground shadows).
    - *`melonDS` audio drifting to mute + periodic clicks*: Likely WSLg audio buffer drift with `AudioSync = false` / `BIFROST_EXT_RAM=1` `ARM9ClockShift = 2` in DS mode; re-test with `AudioSync = true` and confirm unaffected on real 3DS.
    - *Long delay on demo course transitions*: Profile the full 512 KB `TEX_DELTA` + `DL_DEF` burst drain at `SWAP_BUFFERS` and replace global `tex_gen`/`pltt_gen` cache invalidation in `pc_previewer` with per-4 KB-block dirty checks so unchanged textures aren't re-decoded/re-uploaded.

### Phase 5 — Broader Game Compatibility & *Pokémon Black & White* (Gen 5)
- [ ] **`DISPCAPCNT` Render-to-Texture Emulation (`BIFROST_PKT_DISPCAP` `0x04`)**:
  - Intercept DS `DISPCAPCNT` (`0x04000064`) writes and snapshot `TwlBg`'s own 400×240 PICA200 framebuffer inside 3DS VRAM for battle transition swirls, distortions, and motion-blur effects.
- [ ] **LRU Streaming Cache for Seamless Open Worlds**:
  - Support continuous 16–64 KB overworld chunk streaming (*Castelia City*, *Skyarrow Bridge*) via LRU texture/VBO eviction.
- [ ] **`TWLSDK` & Inline Register Support**:
  - Support DSi-Enhanced (`TWLSDK`) resident-ARM9 hooks across overlay reloads, inline `0x04000400..0x040005FF` scanning, and per-game profiles (400×240 vs. 320×240, dual-screen 30 FPS 3D).
- [ ] **Bandwidth Expansion Options (Future / Last-Resort Only if Needed for Heavy Streaming Games)**:
  - **Step 1 (Single-Screen)**: Raise `BFR1` max payload from `65,535 B` (`uint16_t`, ~140 rows) to full `~90 KB/frame` (all 192 rows of `VRAM_A`, **+40%** raw capacity), plus optional lightweight ARM9 LZ4/RLE on `TEX_DELTA`/`DL_DEF` bursts.
  - **Step 2 (Dual-Screen Last Resort — Dual-Channel `LGYFB1` + `LGYFB0`)**: Once Bifröst renders *both* 3DS screens (mirroring Engine B's light 2D UI via compact BG/OAM deltas), repurpose Engine B's Bottom-Screen LCD bus (`LGYFB0`) using a 1:1 `256×192` **15-bit Direct Color Bitmap `BG2`** in `VRAM_C` (since Engine B has no `MODE_FB` LCDC mode) to gain a second `92 KB/frame` tunnel (**~184 KB/frame ≈ 11 MB/s combined**), trading off `VRAM_C` mirroring in Extended RAM and extra VBlank unpack time on ARM11.

### Phase 6 — True Stereoscopic 3D Output (Parallax Barrier Top Screen)
> [!CAUTION]
> **Hardware Safety Hold (New 3DS LCD DC-Bias Image Retention Incident — See [docs/FINDINGS.md](docs/FINDINGS.md) §8.14)**:
> An early stereo prototype that wrote `LCD_PARALLAX_PWM` (`0x1ED02004 = 0x0A390A39`) and `LCD_PARALLAX_CNT` (`0x1ED02000 = 0x00010001`) every VBlank and drove `PDC0` stereo bit `0x20` with a single-buffered, sub-60 Hz `right_fb` caused severe **flickering LCD image retention** (persisting across a reboot before gradually clearing on a bright white 2D screen with 3D OFF).
> **Strict DO NOT DO rules before revisiting Phase 6:**
> 1. **NEVER** write `0x1ED02004` (`LCD_PARALLAX_PWM`) inside a per-frame loop / VBlank hook (resetting an AC liquid-crystal PWM counter every 16.7 ms applies net DC bias; `TwlBg` already initializes it once at boot `0x00103F4E`).
> 2. **NEVER** write `0x1ED02000` (`LCD_PARALLAX_CNT`) per frame (only ever on state transitions, and ONLY after verifying New 3DS's full `gsp`/`qtm`/`i2c::LCD` multi-zone barrier & backlight setup — do not assume Old 3DS `0x00010001` alone is safe on New 3DS).
> 3. **NEVER** enable `PDC0` column-interleaved stereo (`bit 5 = 0x20`) with a single-buffered, stale, or asymmetrically updated right-eye framebuffer (alternating odd/even columns at sub-60 Hz can phase-lock with the LCD panel's 60 Hz AC column-inversion polarity and induce severe DC-bias retention).
- [ ] **Stereo `PDC0` & Parallax Barrier Bring-Up (Blocked on Full `gsp`/`qtm` Reverse-Engineering)**:
  - Reverse-engineer Nintendo's exact CTR `gsp` + New 3DS `qtm` parallax-barrier enable/disable sequence (including I2C/IO-expander state and backlight compensation) before ever enabling `0x1ED02000` on physical New 3DS hardware.
  - Allocate a **double-buffered** Right-Eye framebuffer swapped in strict lock-step with Left-Eye (`PDC0_FB_A_RIGHT_1/2` at `0x1EF00494`/`0x498`) — never single-buffered.
  - Read the 3D depth slider via `TwlBg`'s MCU I2C helper (`0x001111E5`, reg `0x08`) to scale stereo depth dynamically and keep the barrier cleanly OFF at 0%.
- [ ] **Dual-Eye Off-Axis Projection & Orthographic Auto-Bypass**:
  - Render the decoded `GXFIFO` scene twice per frame on PICA200 (zero extra NDS → 3DS bandwidth) using asymmetric off-axis frustum shifts (`±d` view-space X offset + `∓d / z_conv` projection shift).
  - Detect orthographic `PROJECTION` matrices to automatically keep 3D-rendered menus/skyboxes flat at screen depth, and composite 2D `BIFROST_PKT_OAM_HUD` overlays at zero parallax.
  - Add per-game `eye_separation` and `convergence` presets (note: New 3DS runs in classic sweet-spot 3D since `TWL_FIRM` does not run CTR `qtm` face tracking).

---

## Public Release / Open-Source Readiness

Checklist before flipping the repository from private to public:

- [x] **Top-level `README.md` refresh**: Status table, architecture diagram, build/patch/deploy quick-start, legal/BYO section and hardware-safety note done.
  - [x] Real New 3DS screenshots + short gif (*Mario Kart DS*) added to `README.md` (`docs/assets/`). A 5-scene demo clip could still be added.
- [x] **Contributor onboarding & licensing**: `LICENSE`, `CONTRIBUTING.md`, `.github/` issue + PR templates. (Curated "good first issues" list intentionally dropped for now.)
- [x] **Pre-public repo hygiene & legal audit** (2026-12-28): All 45 commits / 55 tracked files audited — no ROMs, `TwlBg.cxi`, BIOS/NAND, binaries, keys, or local paths in tracked files or history (largest blob is the 6.9 MB `docs/assets/bifrost.gif`); single author identity is the GitHub noreply address; BYO-ROM / BYO-`TwlBg.cxi` documented in `README.md`.
  - [x] Owner decisions (2026-12-28): `LICENSE` stays as custom "MIT + NO CLAUDE"; `docs/twlbg_n3ds_ref.c` (short, non-compiled `TwlBg` reference) stays published; `docs/FINDINGS.md` is left untouched for now.
  - [ ] Switch repo to public in GitHub settings (remote: `P2-718na/project-bifrost`, branch `master`).
