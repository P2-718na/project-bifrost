# NDS-on-3DS Native Resolution Rendering (`TwlBg`) — Technical Findings & Architecture

*Last updated: 2026-12-23*

> **Naming note:** `loki.nds` in this document is a development shorthand for the patched *Mario Kart DS* ROM (`dumps/mkds_bifrost.nds`). `tools/deploy_sd.py` copies it to the SD card as `roms/nds/loki.nds`.

## 1. Project Goal

Render Nintendo DS 3D games at the Nintendo 3DS Top Screen's **native 240p resolution** (**400×240** widescreen 15:9, or **320×240** pillarboxed 4:3) while running natively inside `TWL_FIRM` (hardware DS/DSi mode), by intercepting 3D draw commands on the NDS ARM9 CPU and executing them on the 3DS ARM11 **DMP PICA200 GPU** inside `TwlBg.cxi`.

---

## 2. Current Repository State (`nds-3d-poc`)

| Component | Key Files | Status |
| :--- | :--- | :--- |
| **NDS ARM9 Producer PoC** | `source/main.c`, `include/shared_scene.h`, `nds-3d-poc.nds` | **Working** on hardware & melonDS (interpreter). Draws a spinning 3D cube locally at 256×192, displays diagnostics on the bottom screen, and writes a `SharedScenePacket` (`'3DSP'`) to `0x037F8000`. *(Note: CP15 MPU Region 3 override on `0x03000000` breaks melonDS JIT but runs in interpreter/hardware.)* |
| **3DS 400×240 Renderer PoC** | `ctr_renderer/source/main.c`, `ctr_renderer/source/vshader.v.pica`, `ctr_renderer/ctr_renderer.3dsx` | **Working** standalone in CTR `.3dsx` mode. Renders the cube smoothly at native **400×240** using Citro3D and a PICA200 vertex shader. |
| **CXI Unpack/Repack Utility** | `repack_twlbg.py` | **Working** for NCCH/ExeFS SHA-256 hash recalculation, *provided* `.code` BLZ compression is handled properly first. |
| **ARM11 `TwlBg` Hook Attempt** | `hook.s`, `inject_hook.py`, `TwlBg.cxi.hooked` | **Broken (Black Screen on TWiLight Menu++ boot)**. Root causes documented below. |

---

## 3. Root-Cause Diagnosis: Why the Last Attempt Failed

Testing `TwlBg.cxi.hooked` at `sd:/luma/sysmodules/TwlBg.cxi` caused the 3DS to freeze on a black screen as soon as `TWL_FIRM` launched (before TWiLight Menu++ could appear). Reverse-engineering `TwlBg.cxi` revealed **three separate layers of issues**:

### 3.1. Immediate Crash Cause: Patching `TwlBg.code.bin` While Still BLZ-Compressed
At the end of the October 2026 session, it was assumed `hook.s` executed and triggered a Data Abort reading `0xEFF80000`. **In reality, `hook.s` never executed a single instruction:**

* **ExHeader Compression Flag**: `TwlBg.cxi`'s ExHeader (`offset 0x20D`) has `SCI Flags = 0x01` (`CompressedExefsCode = True`).
  * Compressed `.code` size in ExeFS: **`0x13A800` bytes** (1,288,192 bytes).
  * Decompressed `.code` size in RAM: **`0x1A9EC0` bytes** (1,744,576 bytes):
    * `.text`: `VAddr 0x00300000`, size `0x46978` (71 pages / `0x47000`)
    * `.rodata`: `VAddr 0x00346978`, size `0x16308C` (356 pages / `0x164000`)
    * `.data`: `VAddr 0x004A9A04`, size `0x4BC` (1 page / `0x1000`)
    * `.bss`: `VAddr 0x004A9EC0 .. 0x004BAE10`, size `0x10F50`
* **Why `0x00300862` Looked Uncompressed**: Nintendo's BLZ (Backward LZ77) footer at the end of `TwlBg.code.bin` specifies `comp_size = 0x139CF4`, `hdr_len = 8`, `add_size = 0x6F6C0`, leaving an **uncompressed prefix of `0xB0C` bytes (`0x0000..0x0B0B`)** at the start of the file. Because `0x862 < 0xB0C`, disassembling offset `0x862` happened to show real Thumb instructions (`blx 0x003054B8`).
* **Stream Corruption**: Everything from `0xB0C` to `0x13A800` is compressed backwards-LZ77 data. `inject_hook.py` searched the *compressed* binary for `0xFF` bytes, mistook 48 bytes of `0xFF` at compressed offset `0x3E9EC` (BLZ flag bytes indicating runs of 8 LZ back-references) for an executable code cave, and overwrote them with `hook.bin`.
* Running BLZ decompression on `TwlBg_patched.code.bin` confirms that **343,743 bytes of `TwlBg`'s `.text` section were scrambled**, `hook.bin` never existed at `VAddr 0x0033E9EC`, and real `VAddr 0x0033E9EC` is live ARM VFP code rather than a cave.

### 3.2. Architectural Issue: NDS `0x037F8000` and 3DS `0x1FF80000` / `0xEFF80000` Are Not Connected
Even with proper BLZ decompression/recompression, the shared-WRAM design in `shared_scene.h` and `hook.s` cannot cross the TWL ↔ CTR boundary:

1. **`0xEFF80000` is unmapped in `TwlBg`**: Full literal-pool and ExHeader capability analysis of decompressed `TwlBg` confirms `0xEFF80000` is not mapped in `TWL_FIRM` `TwlBg` userland. Dereferencing it causes an immediate ARM11 Data Abort.
2. **Hardware Memory Isolation in `TWL_FIRM`**:
   * **DS Shared WRAM (`0x037F8000`, 32 KB)** resides inside the isolated **LGY (Legacy TWL)** silicon block—it is *not* CTR AXI WRAM (`0x1FF80000`, 512 KB) and cannot be read by ARM11.
   * **CTR AXI WRAM (`0x1FF80000`, 512 KB)** resides strictly on the ARM11 side (hosting `TWL_FIRM` `Kernel11` and `TwlBg` while main FCRAM is switched offline from ARM11 via `PDN_FCRAM_CNT` and handed exclusively to the legacy TWL subsystem).
   * Consequently, **ARM11 and NDS ARM9 share zero directly memory-mapped RAM during active DS gameplay.**

### 3.3. GPU Context Ownership: `TwlBg` Already Drives PICA200 via `DMPGL`
* Decompressed `TwlBg` string & code analysis shows `TwlBg` already initializes and drives the **PICA200 GPU (`0x1EF00000`)** every frame via Nintendo's internal OpenGL-ES-like **`DMPGL`** layer (with built-in shaders exposing `aPosition`, `aColor`, `aTexCoord`, `uModelView`, `uProjection`, and `dmp_TexEnv[0..5]`).
* Specifically, `0x00300862` calls `0x003054B8`, which constructs the 4×4 `uProjection` matrix on the stack, uploads it via `glUniformMatrix4fv` (`0x0031C1B8`), and draws the DS screen quad (`0x003053C4`).
* Initializing a separate `Citro3D` driver blindly inside `TwlBg` would clash with `DMPGL`'s PICA200 register state and command buffers. Instead, our ARM11 renderer must either call `TwlBg`'s built-in `DMPGL` functions or cleanly save/swap PICA200 command buffers at `TwlBg`'s frame boundary.

---

## 4. Verified `TwlBg` Memory Map & Existing `RTCom` Infrastructure

Inspecting the decompressed `TwlBg.cxi` dumped from `sd:/luma/sysmodules/TwlBg.cxi` revealed that **it was already patched by Sono's `TWPatch`**, giving us major built-in capabilities out of the box:

### 4.1. `TwlBg` Process Address Space (in `TWL_FIRM`)
| Virtual Address | Purpose |
| :--- | :--- |
| `0x00100000 .. 0x001FD800` | Original `TWL_FIRM` static/shared code & data (mapped via ExHeader `Desc[14]: PA 0x00380000`) |
| **`0x00201000`** | **Pre-allocated RWX ARM11 Plugin Buffer** created by `TWPatch`'s `RTCom` |
| `0x00300000 .. 0x00346978` | Relocated `TwlBg` `.text` (executable code) |
| `0x00346978 .. 0x004A9A04` | Relocated `TwlBg` `.rodata` (shaders, layouts, tables) |
| `0x004A9A04 .. 0x004BAE10` | Relocated `TwlBg` `.data` + `.bss` (stack pointer initialized to `0x004B2CB8`) |
| `0x1EC03000 .. 0x1EC03400` | PXI / Interrupt registers |
| **`0x1EC11000 / 0x1EC11200`** | **`LGYFB0` (Bottom Screen) & `LGYFB1` (Top Screen) Legacy Framebuffer Capture Hardware** |
| `0x1EC40000 .. 0x1EC48000` | `CFG11` / `LGY` control & **`0x1EC47100` (`LGY_RTC` registers used by `RTCom`)** |
| `0x1ED02000 .. 0x1ED02C00` | `PDC0` / `PDC1` (3DS LCD Display Controllers) |
| **`0x1EF00000 .. 0x1EF018C0`** | **DMP PICA200 3D GPU Hardware Registers** |
| **`0x1F300000 .. 0x1F5FFFFF`** | **3DS VRAM** (renderbuffers, `LGYFB` capture textures, ~2.5–3.0 MB free for custom textures/VBOs) |
| `0x1FF00000` | DSP RAM |

### 4.2. `RTCom` Is Already Active in Both Old 3DS & New 3DS `TwlBg.cxi`
Disassembly confirms `TWPatch`'s `RTCom` handler runs every frame with identical ABI across both console families, polling `LGY_RTC` (`0x1EC47100` offset `+0x12`):

| Console Dump | Decompressed `.code` Size | `.text` Size | `RTCom` VAddr | Top-Screen `DMPGL` Callsite | Original Target (`blx`) |
| :--- | :--- | :--- | :--- | :--- | :--- |
| Old 3DS (`dumps/TwlBg.cxi`) | `0x1A9EC0` | `0x046978` | `0x0031F328` | `0x00300862` (`F004 EE2A`) | `0x003054B8` |
| New 3DS (`dumps/TwlBg_n3ds.cxi`) | `0x1AA750` | `0x04720C` | `0x0031F580` | `0x003008B2` (`F004 EE38`) | `0x00305524` |

Both builds enable privileged SVCs `0x7A` & `0x7C` and expose the pre-allocated RWX plugin buffer at `0x00201000`. `arm11_plugin/src/plugin.s` auto-detects New 3DS vs. Old 3DS by verifying the original Thumb halfwords at the callsite before writing a RAM-only `blx` hook.

* **Command `0x41` (`'A'`)**: Writes incoming byte from NDS ARM7 sequentially into ARM11 RAM at `0x00201000` (offset `-4` + counter).
* **Command `0x42` (`'B'`)**: Executes `svc 0x7A` (`svcInvalidateInstructionCacheRange`—already enabled in `TwlBg.cxi`'s ExHeader alongside `svc 0x7C` `svcBackdoor`) to make uploaded ARM11 code executable.
* **Command `0x44` (`'D'`)**: Branches (`blx r2`) directly into `0x00201000` on ARM11 inside `TwlBg`'s render loop and returns a 1-byte status result back over `LGY_RTC`.

> **Implication**: During development, we do **not** even need to repack `TwlBg.cxi` to test ARM11 rendering code—`nds-3d-poc.nds` can upload and invoke its ARM11 renderer plugin dynamically at runtime via `RTCom`, keeping TWiLight Menu++ 100% safe from boot crashes.

---

## 5. Dual-Channel Data Bridge Architecture (NDS → ARM11 at 60 FPS)

Because NDS RAM and ARM11 RAM are isolated in `TWL_FIRM`, we combine the two hardware buses that physically cross the `LGY` boundary:

```
┌───────────────────────────┐                     ┌──────────────────────────────────┐
│    NDS Subsystem (LGY)    │                     │      3DS ARM11 (TwlBg.cxi)       │
│                           │  1. RTCom (LGY_RTC) │                                  │
│  ARM7 ◄───────────────────┼────────────────────►│  0x0031F328 -> Plugin @ 0x201000 │
│   ▲   (Code upload, ACK,  │     0x1EC47100      │  (Bootstraps ARM11 hook, sync)   │
│   │    small control msg) │                     │                                  │
│  ARM9                     │  2. LGYFB1 HW DMA   │                                  │
│   │   VRAM_A (MODE_FB0) ──┼────────────────────►│  0x1EC11200 -> 3DS VRAM Buffer   │
│   └── 256x192x15-bit raw  │  92,160 B/frame     │  Decodes GXFIFO + Texture deltas │
│       command/tex packet  │  (5.5 MB/s @ 60Hz)  │  Renders 400x240 on PICA200 GPU  │
└───────────────────────────┘                     └──────────────────────────────────┘
```

1. **Control & Bootstrap Channel (`RTCom` via `LGY_RTC` `0x1EC47100`)**:
   * Bidirectional, low bandwidth (~bytes/frame).
   * Uploads the ARM11 renderer plugin to `0x00201000` at NDS game startup, configures `LGYFB1` for raw 1:1 unfiltered capture, and handles handshakes/mode flags.
2. **High-Bandwidth Command & Asset Stream (`VRAM_A` → `LGYFB1` `0x1EC11200`)**:
   * Unidirectional (NDS → ARM11), **92,160 lossless bytes/frame (5.53 MB/s at 60 FPS)** with zero CPU polling (pure hardware DMA).
   * Since ARM11 replaces the Top Screen with native 400×240 PICA200 output, NDS ARM9 sets Top Screen `DISPCNT = MODE_FB0` (direct `VRAM_A` bitmap display). Every `uint16_t` pixel written to `VRAM_A` (`256 × 192 = 49,152` pixels) delivers **15 exact, lossless bits** across `LGYFB1` into 3DS VRAM every VBlank, while Bottom Screen (`LGYFB0`) continues rendering normal 2D DS gameplay/touch UI untouched.
   * On pure 2D screens (when 3D is inactive), ARM9 omits the packet magic header and restores normal `DISPCNT`, so `TwlBg` automatically falls back to displaying the standard 2D Top Screen.

---

## 6. Scaling to Commercial Games (Case Study: *Mario Kart DS*)

### 6.1. Can We Preload *All* Game Assets Into 3DS VRAM at Boot, or Per-Scene?
* **Entire ROM at initial boot — No (>6 MB)**:
  * *Mario Kart DS* is a 32 MB ROM (~24+ MB of compressed `.carc` archives). Excluding ~7 MB of audio, all 32 tracks, battle stages, 36 karts, and characters decompress to **~40–60 MB** of raw DS assets.
  * Furthermore, PICA200 does not natively sample DS 2bpp (`4x4` compressed) or 4bpp/8bpp paletted textures; expanding DS 4bpp paletted textures (`BGR555` + 1-bit alpha) into PICA200 16-bit `GPU_RGBA5551` multiplies texture size by **4×** (pushing the full ROM's textures past ~100 MB).
  * Inside `TwlBg`, 3DS VRAM is **6 MB total**, of which `TwlBg`'s 400×240 + 320×240 double-buffered color/depth renderbuffers, `LGYFB` capture buffers, and UI leave roughly **~2.5–3.0 MB of free 3DS VRAM** (and main 128 MB FCRAM is isolated to the TWL side).
* **Preloading *Per-Race / Per-Scene* into 3DS VRAM — YES (Fits Easily!)**:
  * A single DS scene can **never** exceed the DS hardware ceiling of **512 KB of active 3D Texture VRAM** (typically 256–384 KB per *Mario Kart DS* race) and ~1 MB of active models in DS Main RAM.
  * Decoded into 16-bit PICA200 `RGBA5551` / `RGBA4` textures (or PICA200 hardware **4bpp/8bpp `ETC1`/`ETC1A4`**, which keeps 512 KB at ~0.5–1.0 MB!) plus cached static VBOs (~0.3–0.5 MB), **100% of an active race's textures and static track/kart meshes (~1.5–2.5 MB total) fit inside free 3DS VRAM**.
  * *Mario Kart DS* already has a ~1-second fade-to-black course loading screen where it uploads the track & racer textures via `GX_BeginLoadTex` / `GX_EndLoadTex`. Streaming 384–512 KB across `LGYFB1` during that load takes only **~6 frames (~0.1 seconds)**. Once cached in 3DS VRAM, active 60 FPS race frames only transmit **~4–8 KB/frame** of matrix updates, draw-mesh IDs, and 2D HUD OAM state!

### 6.2. Additional Real-Game Considerations
* **Top-Screen 2D HUD Compositing**: During races, *Mario Kart DS* overlays 2D sprites/tiles (lap counter, item roulette, `"1st"` indicator) onto the Top Screen. Because `VRAM_A` is occupied transmitting our binary packet, ARM9 appends Engine A's `OAM` (1 KB), 2D palettes (1 KB), 2D registers (~96 B), and dirty HUD tile deltas (~1–2 KB) to the `LGYFB1` packet so ARM11 composites crisp 2D HUD quads over the 400×240 3D scene.
* **ARM9 CPU & RAM Headroom**: Unlocking **TWL 134 MHz ARM9 clock (2× DS speed)** and **DSi Extended RAM (`0x0C400000`, +12 MB unused by DS titles)** gives our ARM9 capture code megabytes of shadow RAM (e.g. shadowing `VRAM_A` textures so `VRAM_A` can act as the `MODE_FB0` transmitter) with zero slowdown to the game.

### 6.3. Generic Data Bridge vs. Per-Game Patching
* **ARM11 `TwlBg` Renderer & `LGYFB1` Protocol — 100% Universal**:
  * Every DS 3D game targets the exact same fixed-function hardware **`GXFIFO` (`0x04000400`)** (~35 opcodes). Once `TwlBg` implements the `GXFIFO` + Texture + 2D HUD renderer on PICA200, the ARM11 side works across all games without per-game code.
* **NDS ARM9 `GXFIFO` & VRAM Capture — ~80–90% Generic via Automated Binary Hooking**:
  * Writes to `0x04000400` cannot be snooped passively in hardware, so ARM9 code must intercept them.
  * Like `nds-bootstrap`, an automated patcher can scan any `.nds` binary for standard `NitroSDK` signatures (`MI_SendGXCommand*`, `G3_SwapBuffers`, `GX_BeginLoadTex` / `GX_EndLoadTex`, `DMA3` GXFIFO transfers) plus scan literal pools for inline `0x04000400..0x040005FF` register writes.
  * **Small Per-Game Profiles** are only needed for:
    1. **400×240 Widescreen Frustum Culling** (reusing TWiLight Menu++ / TWPatch's existing per-game widescreen aspect-ratio table; 320×240 4:3 needs none).
    2. **Special `DISPCAPCNT` modes** (dual-screen 30 FPS 3D or render-to-texture shadow/blur passes; *Mario Kart DS* is single-screen 60 FPS 3D).

---

## 7. Concrete Next-Steps Roadmap

1. **Milestone 1 — Safe `RTCom` ARM11 Handshake (No `TwlBg.cxi` Modification)**:
   * Restore the working TWPatch-generated `TwlBg.cxi` backup on the 3DS SD card.
   * Add an ARM7 `RTCom` driver to `nds-3d-poc` that uploads a small ARM11 stub to `0x00201000` (`CMD 0x41` + `0x42`) and exchanges a live frame counter (`CMD 0x44`) displayed on the NDS bottom screen.
2. **Milestone 2 — Native 400×240 Cube Inside `TwlBg` (`DMPGL` / PICA200)**:
   * Decompile `TwlBg`'s `DMPGL` draw pipeline (`0x0030084A`, `0x003053C4`, `0x003054B8`, `0x0031C1B8`) using Ghidra (`C:\GHIDRA`) on decompressed `TwlBg` (`base 0x00300000`).
   * Drive the 400×240 spinning cube on the 3DS Top Screen inside `TWL_FIRM` using live rotation angles sent from `nds-3d-poc.nds` over `RTCom`.
3. **Milestone 3 — High-Bandwidth `VRAM_A` → `LGYFB1` Command Tunnel**:
   * Set `LGYFB1` (`0x1EC11200`) to unfiltered 1:1 capture, transmit serialized vertex/matrix buffers via `VRAM_A` (`MODE_FB0`) with a magic header + CRC, and render dynamic geometry sent from NDS ARM9 at 60 FPS.
4. **Milestone 4 — Universal `GXFIFO` + Per-Scene Texture Cache & *Mario Kart DS* Test**:
   * Implement the `GXFIFO` opcode interpreter and 3DS VRAM per-scene texture/VBO cache on ARM11, then hook `NitroSDK` `GX` / `DMA3` functions on a *Mario Kart DS* test build using DSi Extended RAM (`0x0C400000`).

---

## 8. Real New 3DS Hardware Bring-Up Findings (2026-12-23)

Stages 1, 2, and 3 were brought up and **verified end-to-end on real New 3DS hardware** (`dumps/TwlBg_n3ds.cxi` → `dumps/TwlBg_n3ds_bifrost.cxi`). Several pre-hardware assumptions in Sections 4–7 above were corrected directly by live hardware telemetry:

### 8.1. `RTCom` Wire Protocol & Multi-Step ABI
* **Bit Polarity (`M1`)**: `calico` shifts RTC bytes LSB-first while 3DS `LGY_RTC +0x12` (`RtcReg_ClockAdj`) and `+0x13` (`RtcReg_User`) are both bitswapped. Symmetric `bit_reverse8` on **both** registers is verified working on hardware.
* **Transaction Termination**: End `RTCom` transactions with **`CMD 0xFE`** (clears `LGY_RTC +0x13` to `0x00` and exits the polling loop), **not** `CMD 0x83` (keepalive).
* **Multi-Step `CMD 0x44`**: Continuing with `CONT_NEXT = 0x81` passes `r0 = param_byte` and `r1 = step_idx (0, 1, 2, ...)` into the handler, which powers our live 9-step `PEEK32` (`0x40`) hardware memory reader (`step 0`: subcmd, `steps 1..4`: LE address, `steps 5..8`: `*(uint32_t*)(addr & ~3)` LE).

### 8.2. Why Dynamic Runtime Upload & Outer `0x00300000` Failed
1. **`0x00201000` is `XN` (non-executable)** on stock/Luma `TWL_FIRM` without a custom `/luma/twl.firm`, and runtime `svc 0x7A` has a broken MMU mapper (`TWPatch.3dsx` patches it separately).
2. **Dynamic runtime upload to `0x0012F000` fails** due to ARM11 Harvard L1 D-cache / I-cache coherency: user-mode ARM11 cannot execute `mcr p15` cache clean/invalidate, so I-cache fetches stale zeroes.
3. **`svc 0x7C` in `TwlBg` is `KernelSetState`**, *not* `svcBackdoor` (`0x7B`).
4. **`0x00300000` is unmapped at runtime** once `TwlBg` enters DS execution! Confirmed directly via live `PEEK32` on New 3DS:
   * `0x00100540 = 0x4646B4FF` — **live & executable** (RTCom entry inside copied inner segment)
   * `0x00202000 = 0x00000000` — **mapped, zeroed RW AXI WRAM** (safe for mutable state)
   * `0x003008B0` — **silent freeze / unmapped** (jumping to `0x00302728` crashed for the same reason)
   * The active runtime code is **`0x00100000 .. 0x001281CC`**, copied from file `0x0031F040 .. 0x0034720C` at boot (`0x00300150`) and mapped executable via `svc 0x7A(0x00100000, 0x281CC)`.

### 8.3. Working Build-Time Embedding & Live `PEEK32` Debugger
* `arm11_plugin/src/plugin.s` (**240 / 252 bytes**, Thumb-1, position-independent) is embedded at build time via `tools/twlbg_tool.py embed-inner` into the zero-inner-caller cave **`0x00100620 .. 0x0010071B`** (file `0x0031F660`).
* N3DS `RTCom` `[0x0031F63C]` is repointed to **`0x00100621`** (Thumb-1 bit set); `startup_7a`, `.bss`, and `CMD 0x42` stay stock.
* Mutable state lives in **`0x00202000`** (`+0x00` `g_call_count`, `+0x0C` `g_vram_hit_addr`, `+0x14` `g_active_cmd`, `+0x18` `g_peek_addr`, `+0x1C` `g_peek_val`, `+0x20..+0x2C` diagnostic hit/magic words).
* Verified live on New 3DS: `ARM11 RPC: ON 0xB1 M1`, `g_call_count = 0x00000833` (incrementing cleanly), `0x00100540 = 0x4646B4FF`, `0x00100620 = 0x4C30B5F0`.
* *Note*: Old 3DS (`dumps/TwlBg.cxi`) `RTCom` at `0x0031F328` has slightly different relative offsets (`LGY_RTC` literal `0x1EC47100` sits at `+0xB8`), so `embed-inner` is currently N3DS-only until O3DS is inspected & matched.

### 8.4. Verified `LGYFB1` Capture Address & Format (New 3DS)
* **3DS VRAM Address**: **`0x1F3A8180`** (inside `TwlBg`'s Bank B allocation `0x1F300000 .. 0x1F4FD800`, configured at `0x00102998`).
* **Pixel Format**: **32-bit `RGBA8` (`0xRRGGBBAA` little-endian)**.
  * Exact DS 5-bit → 6-bit LCD → 8-bit `LGYFB` expansion: `31 -> 62 -> (62 << 2) | (62 >> 4) = 0xFB`, with `A = 0xFF` → White reads **`0xFBFBFBFF`**.
  * Lossless 5-bit recovery: `(byte >> 3) & 0x1F` (`0xFB >> 3 == 31`).
* **Memory Tiling**: **8×8 Morton Z-order** (256 bytes / `0x100` per tile):
  * `(0, 0)` White at `+0` (`0x1F3A8180`)
  * `(1, 0)` Red at `+4` (`0x1F3A8184`)
  * `(2, 0)` Green at `+16` (`0x1F3A8190`)
  * Tile 1 (`x = 8..15, y = 0`, packet pixels `P8..`) at **`+0x100`** (`+0x100`, `+0x104`, `+0x110`, ...)
* **Hardware Proof**: Live `[X]` stream on New 3DS returned **`LGYFB1: S=1 T=1 B=1`** (sync bar + Morton tiling + exact **`0x31524642` `'BFR1'`** magic decoded from Tile 1).

### 8.5. Stage 4 Hardware-Verified Bring-Up (`TwlBg_n3ds.cxi` Native 400×240 / 320×240)
* **Verified Per-Frame Render & Swap Chain (same thread as `RTCom` at `0x001014F0`)**:
  * `0x00100358` → `0x001132C0` → `0x00111DC0` (frame tick / screen quads) → `0x00103D10` (`glFlush` + `nngxWaitCmdlistDone`) → `0x00105F78` (`nngxSwapBuffers` for `r5 = 0` Top / `r5 = 1` Bottom) → **`0x00106090: bl 0x1088C0`** → `0x001093B8` → `0x0010B1E4` (`PDC0`/`PDC1` flip).
  * AAPCS arguments at `0x00106090`: `(screen, buf_idx, left_fb, right_fb, stride, format, active_idx)`.
* **Boot-Time Embedding (32 KB C Renderer Space, Zero Runtime Upload)**:
  * Compiled freestanding `arm11_renderer/build/arm11_renderer.bin` (**10,348 / 32,768 B**, linked at **`0x0012F000`**, `.text` only, zero `.data`/`.bss`/undefined symbols) is stored inside unused `DsFatalError` `.rodata` at **`0x00394000`**.
  * A 48-byte Thumb-1 boot helper at **`0x00302728`** (hooked from `0x00300166`) runs stock `svc 0x7A(0x00100000, 0x000281CC)`, copies `0x00394000 → 0x0012F000`, calls `svc 0x7A(0x0012F000, aligned_len)`, and restores `r5 = 0` for the `.bss` zero loop.
  * `0x00106090` (file `0x003250D0`) branches to **`0x0012F000`**, keeping the **`0x00100620`** `RTCom` + `PEEK32` debugger active.
* **Active `LGYFB1` Double-Buffer & RW AXI WRAM Layout** (zeroed at boot by `0x00300142`):
  * **`*(uint32_t *)0x0012A5FC`**: active completed Top-Screen `LGYFB1` buffer VA (fallback `0x1F3A8180`).
  * `0x00202000..0x0020203F`: `RTCom` + `PEEK32` debugger state (`0x00100620`).
  * `0x00202040..0x00202080`: Stage 4 telemetry (`swap_frames`, `top_fb_va`, `top_stride`, `top_format`, `bfr1_status`, `bfr1_frame_id`, `bfr1_flags_len`, `bfr1_crc_ok_cnt`, `bfr1_hold`, `last_frame_id`, `last_flags`, `last_lgy_va`, `tri_count`, `last_payload_len`, `psc_spins` `0x00202078`, `p3d_spins` `0x0020207C`, `ppf_spins` `0x00202080`).
  * `0x00203000`: last valid `GXFIFO` payload (4 KB); `0x00204000`: `BifrostGxState`; `0x00206000`: `out_tris[512]` (18 KB); `0x0020C000`: `uint16_t zbuf[400 * 240]` (192 KB); `0x0023B000`: temp decode buffer (4 KB).
* **Hardware Status & Open Polish Items**:
  * **Stage 4a (Takeover)**: Working — crisp native 400×240 / 320×240 takeover, VBlank-timed `VRAM_A` encoding (`DC_FlushRange` 4 KB) + 6-frame hold hysteresis + seamless `[B]` fallback.
  * **Stage 4b (Live `GXFIFO` 3D)**: Working — spinning cube + orbiting pyramid render sharp & solid at native 400×240 (15:9) / 320×240 (4:3) with proper Z-sorting (fixed signed 32-bit Z overflow with 12-bit fractional Z in `[0, 32766]` + delta-form plane equations + back-face culling + zero screen-switch flicker).
  * **Remaining Issues**:
    1. Occasional short vertical dark slits on cube/pyramid faces (suspected 32-byte ARM11 L1 D-cache line = ~10.67 vertical `BGR8` pixels not flushed before `PDC0` flip).
    2. Software rasterizer framerate is lower than native 60 Hz DS — next major step is migrating from CPU rasterization to hardware **PICA200 (`DMPGL` / `GX_ProcessCommandList` at `0x0010C338`)**.
* **Full SD Backup**: Complete 1,386-file (2.64 GB) SD card backup is saved in gitignored `dumps/sd_backup/` (`.backup_complete` sentinel present). `tools/deploy_sd.py` handles SHA-256 verified deployment and locale-independent Win32 safe ejection.

### 8.6. Stage 4c Hardware DMP PICA200 Bring-Up (`TwlBg_n3ds.cxi`)
* **Dedicated VRAM Bank A Buffers** (`PA = VA - 0x07000000`):
  * `0x1F200000` (`PA 0x18200000`): Color renderbuffer (`240 × 400 × 4 = 0x5DC00` B, tiled `RGBA8`, 384 KB slot).
  * `0x1F260000` (`PA 0x18260000`): Depth renderbuffer (`240 × 400 × 4 = 0x5DC00` B, tiled `D24S8`, 384 KB slot).
  * `0x1F2C0000` (`PA 0x182C0000`): Vertex buffer (`PicaPosColorVert`, 28 B/vert, 128 KB slot).
  * `0x1F2E0000` (`PA 0x182E0000`): PICA200 command list (16 KB slot).
* **Verified `TwlBg_n3ds` Inner GX Wrappers (Thumb, bit 0 set) & Busy Bitmask**:
  * `0x001093DD`: `GSPGPU_FlushDataCache(addr, size)`
  * `0x0010C2FD`: `GX_MemoryFill(buf0, end0, fill0, ctrl0, buf1, end1, fill1, ctrl1)` (`ctrl = 0x0201` for 32-bit fill + start; sets `gx_ctx+0x58 = 3` only when `buf1 != 0`)
  * `0x0010C339`: `GX_ProcessCommandList(cmd_va, cmd_size, flush_cache, flags)`
  * `0x0010C391`: `GX_DisplayTransfer(src_va, src_w, src_h, dst_va, dst_w, dst_h, flags)`
  * **`*(volatile uint32_t *)0x0012BF8C`** (`gx_ctx 0x0012BF38 + 0x54`): IRQ-cleared GX busy bitmask (bit 0 = `PSC`, bit 4 = `PPF`, bit 5 = `P3D`). Replaces `REG_P3D_CNT` (`0x1EF018F0`), whose bit 0 does not clear on completion.
* **Key PICA200 Register Findings (Matched Against `libcitro3d.a`)**:
  * `GPUREG_VIEWPORT_INVW` (`0x0042`) / `INVH` (`0x0044`) require `f32tof31(2.0f / dim) << 1`.
  * With `DEPTHMAP_SCALE = -1.0f`, `DEPTHMAP_OFFSET = 0.0f`, `depth_clear = 0.0`, and `DEPTH_COLOR_MASK = 0x00001F71` (`GPU_GEQUAL`), tilted projection row 2 must be `z_pica = 0.5f * rz - 0.5f * rw` so Near (`-rw`) maps to `depth = 1.0` and Far (`0`) maps to `depth = 0.0`.
  * In 4:3 pillarbox mode (`[L/R]`), clearing full `0x5DC00` B to black followed by a second single-buffer `GX_MemoryFill` on `PICA_COLOR_VA + 0x9600 .. + 0x54600` (exact 8-row tile boundaries `y = 40..359`) paints the inner 320×240 viewport navy with black sidebars.
  * Must zero stale `TwlBg` attribute buffers `0x0206..0x0226`, disable `TwlBg` texunit `0x0080` (`0x00011000`), disable GSH (`0x0229`/`0x0252`/`0x0254`/`0x0289`), and emit `VERTEX_OFFSET (0x022A) = 0`, `GEOSTAGE_CONFIG2 (0x0253)`, and `VTX_FUNC (0x0231) = 1`.
* **Real New 3DS Hardware Verification**:
  * `arm11_renderer.bin` (`10,124 / 32,768 B`, `.text` only, `0` data/bss/undef).
  * Vertical ARM11 L1 D-cache dark slits are **100% eliminated** via hardware `DisplayTransfer`.
  * Shapes, Gouraud shading, Z-sorting, and 4:3 pillarbox aspect ratio all **display properly** on real New 3DS hardware.
  * Open polish items deferred to telemetry dashboard diagnosis: returning `LGYFB1` data-page flicker and framerate optimization.
* **NDS Telemetry HUD, Scene Switcher & ROM Icon**:
  * `BifrostStage4Telemetry` extended with per-stage GPU wait spin counters (`psc_spins` `0x00202078`, `p3d_spins` `0x0020207C`, `ppf_spins` `0x00202080`).
  * `nds/include_ipc.h` adds presets `11..15` (`crc_ok_cnt`, `tri_count`, `psc_spins`, `p3d_spins`, `ppf_spins`) and background `BIFROST_IPC_TELEM_POLL` (`0x00060000`, reply events `8`/`9`) so auto-polling never clobbers manual `[SELECT]` `PEEK32`.
  * Bottom-Screen dashboard shows live `A11 FPS`, `CRC %`, `tri_count`, signed `bfr1_status`, `PSC`/`P3D`/`PPF` spins, and `swap_frames`.
  * `[LEFT/RIGHT]` cycles 3 test scenes in `common/src/bifrost_demo_scene.c` (`Cube+Pyramid`, `3x3 Stress Grid`, `Aspect Framing`), all verified `<= 1024` GXFIFO words in `tests/test_runner.c`.
  * `tools/gen_nds_icon.py` extracts frame 0 of `docs/assets/bifrost.gif` into a 630-byte 32×32 4bpp transparent BMP (`nds/icon.bmp`) embedded by `ndstool`.
* **First Hardware Telemetry Capture & Root-Cause Fixes**:
  * Captured live telemetry on real New 3DS: **`PSC = 3539`, `P3D = 2233`, `PPF = 2091`** (all < 1% of the 500,000 spin guard — proving PICA200 runs well within a single 60 Hz frame budget with zero wait timeouts!), `Swp` is a monotonic cumulative frame counter (`14700+`, not a memory leak).
  * **Root cause of `[A]+[X]` crash / missing cube**: ARM7 has a single command slot (`s_pending_cmd`), so periodic `PROBE_LGYFB1` (3 MB VRAM scan) collided with `TELEM_POLL`, starving `TwlBg`'s loop and risking `rtcom_peek32()` address desync into `ldr r2, [r2]`.
  * **Root cause of raw-data flicker & lag**: CPU-encoding directly into `VRAM_A` inside VBlank tore across scanline 0, especially on the larger `3x3 Stress Grid` scene.
  * **Fixes applied**: (1) `rtcom_peek32()` echo verification on address steps `0..2` before ARM11 dereferences `OFF_PEEK_ADDR`; (2) unified `s_ipc_in_flight` lock in ARM9, periodic `PROBE_LGYFB1` removed, `TELEM_POLL` throttled to every 20 frames, FPS baseline seeded on first sample; (3) pre-VBlank encode + `DC_FlushRange` into aligned `s_vram_stage[2560]` followed by atomic `dmaCopyWords(3, ...)` at VBlank start; (4) HUD refresh reduced to every 15 frames.

### 8.7. Fast-Iteration 400×240 PC Previewer (`pc_previewer/`)
* **Zero-Dependency Toolchain Selection**: Neither SDL2 dev headers nor Pygame/PyOpenGL/GLFW were installed in the dev environment, whereas Windows has MinGW.org GCC 6.3.0 (`opengl32`, `gdi32`, `user32`, `winmm`, `ws2_32`) and WSL Ubuntu 24.04 has `gcc` + `libgl-dev` + `libx11-dev` (`DISPLAY=:0`). `pc_previewer/` is therefore written in pure C99 + OpenGL 1.1 with a compact `#ifdef _WIN32` (`Win32/WGL`) / POSIX (`X11/GLX`) shim, linking directly against `common/src/bifrost_protocol.c`, `common/src/bifrost_gxfifo.c`, and `common/src/bifrost_demo_scene.c`.
* **Build Commands**:
  * Windows native (MinGW): `mingw32-make -C pc_previewer` → `pc_previewer/bifrost_preview.exe`
  * WSL / Linux: `make pc_previewer` → `pc_previewer/bifrost_preview`
  * Both compile cleanly with `-std=c99 -O2 -Wall -Wextra -Werror`.
* **Pipeline Parity**:
  * Executes the full `BFR1` `VRAM_A` (256×192 15-bit) encode → optional hardware-exact 3DS `LGYFB1` 8×8 Morton Z-order `RGBA8` (`0xRRGGBBFF`, `r5 -> r6 -> r8`) simulation → `bifrost_decode_morton_rgba8_frame()` (or direct `bifrost_decode_vram_frame()`) → `bifrost_gx_execute()` → 400×240 (15:9) / 320×240 (4:3 pillarbox with pure black sidebars and `0x0C1224FF` navy clear) OpenGL render, with 6-frame hold hysteresis and 60 FPS pacing.
  * Note: OpenGL 1.1 backbuffer rendering stays anchored at `(0, 0, 400, 240)` (enforced min client size), so `--dump-ppm <path>` / `[S]` always captures exact native 400×240 pixels via `glReadPixels`, and scaling (`1`/`2`/`3` or resize) copies via `glCopyTexSubImage2D` to a 512×256 `GL_NEAREST` texture.
* **Keyboard Controls**: `[A]`/`[Tab]` aspect (`15:9` / `4:3` / `stretch`), `[←]`/`[→]` (or `[P]`/`[N]`) scene switch, `[Space]` pause, `[R]` reset angle, `[M]` Morton vs. direct RGB555, `[W]` wireframe, `[V]` raw 256×192 `VRAM_A` tunnel view, `[1]`/`[2]`/`[3]` window scale, `[S]` save `bifrost_frame_<n>.ppm`, `[Esc]`/`[Q]` quit.
* **Phase 4 melonDS `VRAM_A` TCP Protocol (`--tcp <port>`)**:
  * Listens non-blocking on `127.0.0.1:<port>`. Each frame is framed as **`[uint32_t LE byte_len (1..98304)][byte_len bytes of raw VRAM_A RGB555]`** (zero-padded to 98,304 B if shorter). Supports split reads, drains queued frames to show the latest frame, reconnects cleanly, and honors `BIFROST_FLAG_PILLARBOX_4_3` / `BIFROST_FLAG_WIDESCREEN_15_9` unless overridden by `[A]`/`[Tab]` or `--aspect`.
  * Static raw dumps can also be loaded via `--vram-file <path>`.
* **Verification**: Verified all 5 captured 400×240 screenshots (`Cube+Pyramid` 15:9, `3x3 Stress Grid`, `Aspect Framing` 4:3 pillarbox & 15:9, and raw `VRAM_A` sync bar), verified Morton `RGBA8` vs. direct `RGB555` CRC parity (`0x2DCF`), verified `--vram-file` honoring embedded 4:3 flags (`crc=0xEE24`), and verified `--tcp 19400` receiving full and split-chunk frames cleanly.

### 8.8. Phase 3a — DS Texture Streaming (`TEX_DELTA` / `BUNDLE`) & Decoders
* **Protocol Framing (`common/include/bifrost_protocol.h`)**:
  * Added **`BIFROST_PKT_BUNDLE` (`0x05`)** with 4-byte-aligned `BifrostSubPacketHeader { pkt_type, flags, len }` (`bifrost_bundle_append` / `bifrost_bundle_next`), letting one `VRAM_A` frame carry `TEX_DELTA` + `GXFIFO` (and later `OAM_HUD`) while keeping nested `GXFIFO` streams naturally 4-byte aligned and remaining 100% backwards-compatible with `BIFROST_PKT_GXFIFO` (`0x01`).
* **Freestanding Texture Library (`common/include/bifrost_texture.h`, `common/src/bifrost_texture.c`)**:
  * Zero `malloc`, zero `stdio`, zero writable globals — compiles cleanly into `tests`, `pc_previewer`, `nds`, `ctr_harness`, and future `arm11_renderer`.
  * `BifrostTexMemory` mirrors DS 512 KB Texture VRAM + 96 KB Texture Palette VRAM with `tex_gen`/`pltt_gen` counters and 4 KB dirty bitmasks (`tex_dirty_blocks[4]`, `pltt_dirty_blocks[1]`).
  * `bifrost_tex_diff_4kb_blocks()` compares live VRAM vs. shadow VRAM in 4 KB blocks, emits compact `BIFROST_TEX_DELTA_FLAG_CLEAR` header-only chunks for zeroed blocks, and only updates shadow blocks that fit in the packet budget.
  * Exact DS hardware decoders for all 7 active formats: `A3I5` (1), `4COLOR` 2bpp (2, **palette base `pltt_base << 3`** + `color0_transparent`), `16COLOR` 4bpp (3), `256COLOR` 8bpp (4), `4x4` compressed (5, modes `0..3` with Slot 0/2 → Slot 1 index mapping `0x20000 + ((addr & 0x1FFFF)>>1) + (addr & 0x40000 ? 0x10000 : 0)`), `A5I3` (6), and `DIRECT16` ABGR1555 (7).
* **Batched `GXFIFO` & UV Normalization (`common/src/bifrost_gxfifo.c`)**:
  * Kept `sizeof(BifrostGxState)` unchanged for `arm11_renderer`'s fixed `0x00204000` WRAM slot.
  * Added `BifrostDrawBatch` + `bifrost_gx_execute_batched()`, splitting batches on `teximage_param`, `pltt_base`, or `polygon_attr` changes, transforming UVs by `tex_curr` when `coord_mode == 1`, and normalizing texel coordinates by texture `width`/`height`.
  * Added `bifrost_gxw_teximage_param`, `bifrost_gxw_pltt_base`, and `bifrost_gxw_texcoord`.
* **Demo Scene 4 (`Textured Gallery`) & `pc_previewer/` Cache**:
  * Added `BIFROST_SCENE_TEXTURED_GALLERY` (`--scene 3`) and `bifrost_build_demo_tex_delta()` exercising all 7 active DS texture formats in a single **3,384 B** `BIFROST_PKT_BUNDLE` (3.7% of one `VRAM_A` frame).
  * `pc_previewer/` now decodes `TEX_DELTA`, `GXFIFO`, and `BUNDLE` packets into a 64-entry LRU OpenGL texture cache keyed by `(teximage_param, pltt_base, tex_gen, pltt_gen)` with `[T]` textures toggle (`--no-tex`) and `[F]` nearest/linear filter toggle (`--linear`).
* **Verification**:
  * Host tests: **ALL PASSED** (including `BUNDLE`, `TEX_DELTA` 4 KB diff/clear/OOB rejection, all 7 DS texture formats, batched `coord_mode == 1` UV normalization, and end-to-end `Textured Gallery` 3,384 B over Morton `RGBA8`).
  * Builds: `pc_previewer` (Windows MinGW & WSL Linux), `arm11_renderer` (`10,684 / 32,768 B`, `.text`-only, zero `.data`/`.bss`/undef), `nds/project-bifrost.nds`, and `ctr_harness/ctr_harness.3dsx` all clean with zero warnings.
  * Visual inspection at 400×240 (`15:9`, `4:3`, `--no-tex`, `--linear`): all 7 formats (4bpp tiled cube, 2bpp transparent diamond, 4×4 modes 0–3, DIRECT16 cutout, A3I5 vertical alpha fade, 8bpp transparent-bordered spectrum, A5I3 smooth 5-bit alpha ramp) render cleanly (`pkt=0x05 payload=3384B crc=0x27C5 tris=24 batches=7 tex_cache=7`).

### 8.9. Phase 3b — DS Hardware Lighting, `VECTOR` Matrix Stack & `POLYGON_ATTR`
* **`bifrost_gxfifo` Extensions (Zero `libm`, `sizeof(BifrostGxState) = 4,048 B <= 8,192 B`)**:
  * Added 32-deep 3×3 `BifrostMtx3x3 vec_curr` / `vec_stack[32]` synchronized with `pos_stack` on `PUSH`/`POP`/`STORE`/`RESTORE`, updated on `IDENTITY`/`LOAD_*`/`MULT_*` in `GX_MTX_MODE_POS_VECTOR`, and intentionally left untouched on `MTX_SCALE`/`MTX_TRANS` (exact DS hardware behavior).
  * Implemented `LIGHT_VECTOR`, `LIGHT_COLOR`, `DIF_AMB` (including bit 15 vertex-color override), `SPE_EMI` (bit 15 shininess LUT enable), `SHININESS` (128-entry table), and `NORMAL` per-vertex diffuse + halfway-vector specular lighting (`diff = clamp(-(L·N), 0, 1)`, `spec = clamp(-(H·N), 0, 1)^2` with optional `shininess[clamp(spec * 128, 0, 127)]`).
  * Completed all 4 DS TexCoord transformation modes (`0` raw, `1` TexCoord matrix, `2` Normal source in `GX_CMD_NORMAL`, `3` Vertex source in `submit_current_vertex`).
  * Added `pending_polygon_attr` latching on `GX_CMD_BEGIN_VTXS` (immediate when `!in_begin`), keeping `alpha = 0` wireframe lines opaque (`cur_a = 1.0f`).
  * Added writer helpers: `bifrost_gxw_normal`, `bifrost_gxw_dif_amb`, `bifrost_gxw_spe_emi`, `bifrost_gxw_light_vector`, `bifrost_gxw_light_color`, `bifrost_gxw_shininess`.
* **Demo Scene 5 (`Lit Showcase`) & `pc_previewer/` `POLYGON_ATTR`**:
  * Added `BIFROST_SCENE_LIT_SHOWCASE` (`--scene 4`, **433 GXFIFO words**, **4,116 B** `BIFROST_PKT_BUNDLE`) featuring a warm key light + cool cyan rim light, quartic `SHININESS` ramp, center lit & 4bpp-textured back-face-culled cube, left glossy untextured octahedron, right-bottom translucent glass cube (`alpha=14/31`, depth-write OFF, `FRONT|BACK`), and right-top DS wireframe pyramid (`alpha=0`).
  * `pc_previewer/src/bifrost_gl_renderer.c` now applies per-batch `POLYGON_ATTR` face culling (`FRONT`/`BACK`), `alpha=0` wireframe, `alpha=1..30` translucency + bit-11 depth-write control, bit-14 `GL_EQUAL` depth test, and `MODULATE`/`DECAL` texture env mode.
* **Verification**:
  * Host tests: **ALL 6 SUITES PASSED** (including `sizeof(BifrostGxState) == 4,048 B`, `POS_VECTOR` scale-isolation, `DIF_AMB`/`LIGHT_*`/`NORMAL`/`SHININESS`, mid-`BEGIN` `POLYGON_ATTR` latching, UV modes `2`/`3`, and `Lit Showcase` 433-word fit).
  * Builds: `pc_previewer` (WSL Linux + Windows MinGW), `arm11_renderer` (**`13,420 / 32,768 B`**, `19,348 B` spare, `.text`-only, zero `.data`/`.bss`/undef), `nds/project-bifrost.nds`, and `ctr_harness/ctr_harness.3dsx` all clean with zero warnings.
  * Visual inspection at 400×240 (`--scene 4` at `25°` 15:9, `115°` 15:9, and `25°` 4:3 pillarbox): warm key + cool cyan rim shading, specular face response, textured lit cube, translucent glass cube, and gold wireframe pyramid all render properly (`pkt=0x05 payload=4116B tris=36 batches=4 tex_cache=1`).

### 8.10. Phase 4 Prep — melonDS 1.1 `VRAM_A` → TCP Bridge
* **Why Auto-Clone Instead of Git Submodule**: `project-bifrost` uses **SHA-256** git object format while upstream `melonDS` uses **SHA-1**, so Git forbids adding it as a submodule (`fatal: cannot add a submodule of a different hash algorithm`). Instead, `external/` is gitignored and `tools/build_melonds.sh` (`make melonds`) clones upstream tag `1.1` (`b86390e4428bf38ce4c1ce0e9ca446d6d25955e8`) and applies `tools/melonds_bifrost_bridge.patch` idempotently.
* **Readable Bridge Architecture**:
  * `tools/melonds_bridge/bifrost_bridge.{h,cpp}`: non-blocking-friendly TCP sender (`MSG_NOSIGNAL`, `TCP_NODELAY`, reconnect throttled to every 30 frames). Fast-path skips whenever Engine A is not in `MODE_FB0` (`((dispcnt_a >> 16) & 0xF) != 2`) or when the first 8 RGB555 pixels of `VRAM_A` do not match the `BFR1` sync bar. Sends `[uint32_t LE 98304][98,304 B VRAM_A]` matching `pc_previewer/src/vram_source.c`.
  * Configurable via `BIFROST_TCP_HOST` (default `127.0.0.1`) and `BIFROST_TCP_PORT` (default `19400`; `0` disables).
  * `tools/melonds_bifrost_bridge.patch`: minimal patch adding `BIFROST_BRIDGE_DIR` to `src/CMakeLists.txt` and calling `bifrost_bridge_on_frame(GPU2D_A.DispCnt, VRAM_A);` at the start of `GPU::FinishFrame()`.
* **WSL Build Deps Note**: On Ubuntu 24.04 WSL, `melonDS 1.1` required `cmake ninja-build extra-cmake-modules qt6-base-dev qt6-base-private-dev qt6-multimedia-dev qt6-svg-dev libsdl2-dev libslirp-dev libarchive-dev libenet-dev libzstd-dev libepoxy-dev libfaad-dev`.
* **`nds/project-bifrost.nds` `BUNDLE` Support**: Updated `nds/arm9/source/main.c` (`s_vram_stage[4096]`, `s_tex_delta[4096]`, `s_bundle_buf[6144]`) so `[X]` streams `BIFROST_PKT_BUNDLE` (`TEX_DELTA` + `GXFIFO`) for Scenes 4 & 5 (`Textured Gallery`, `Lit Showcase`), while Scenes `0..2` stay on `BIFROST_PKT_GXFIFO` (`0x01`).
* **Live Usage (WSL)**:
  * Terminal 1: `./pc_previewer/bifrost_preview --tcp 19400` (or on Windows: `.\pc_previewer\bifrost_preview.exe --tcp 19400`)
  * Terminal 2: `./external/melonDS/build/melonDS nds/project-bifrost.nds` (press `[X]` to stream, `[←/→]` to switch scenes, `[L/R]` to toggle 15:9/4:3).
* **Verification**: Built `external/melonDS/build/melonDS` (`4.3 MB`, `--help` OK), rebuilt `nds/project-bifrost.nds` cleanly, passed standalone C++ bridge TCP test (`len=98304 magic=BFR1 ver=1 type=0x05 flags=0x03 fid=123 payload=4116B crc=0xF8C6`, non-`MODE_FB0` and missing sync-bar frames skipped).

### 8.11. Phase 4a — *Mario Kart DS* Automated NitroSDK Patcher, ARM9 Capture Runtime & Live 400×240 Textured Bring-Up
* **MKDS Binary Analysis (`dumps/Mario Kart DS (USA) (En,Fr,De,Es,It).nds`, 32 MB `AMCE`)**:
  * All 4 ARM9 overlays (`OV9[0..3]`) contain **zero** GX register references; all 3D submission lives in static ARM9 + AutoLoad ITCM (`NNS_G3dGeBufferOP_N` at `0x01FF9048`, `NNS_G3dGeSendDL` at `0x01FF9144`).
  * No-Intro Secure Area (`0x4000..0x47FF`) is already decrypted (`0xE7FFDEFF`), making it safe to relocate the expanded uncompressed ARM9 + boot stub + capture runtime + trampolines into MKDS's unused `0xFF` tail at **`0x1860E00`**, preserving the exact 32 MB (**`33,554,432` B**) ROM size and valid header CRC-16 (`0x1A86`).
  * **Dual CP15 MPU Region 1 Gotcha**: NitroSDK `_start` sets Region 1 to `0x0200002D` (8 MB, literal at `0x02000B1C`), and then `OS_Init()` shrinks it back to **`0x0200002B` (4 MB, literal at `0x0200F208`)**. Both literals must be patched to **`0x0200002F` (16 MB)** for code execution at `0x02800000`.
* **`melonDS 1.1` `BIFROST_EXT_RAM=1` Toggle**:
  * Added `bifrost_bridge_ext_ram_enabled()` in `tools/melonds_bridge/bifrost_bridge.{h,cpp}` and hooked `src/NDS.cpp` `NDS::Reset()` via `tools/melonds_bifrost_bridge.patch` to set `ARM9ClockShift = 2; MainRAMMask = 0xFFFFFF;` in DS mode when `BIFROST_EXT_RAM=1`, enabling 16 MB Extended RAM with FreeBIOS before dumping DSi BIOS/NAND.
* **Extended RAM Layout & Freestanding Capture Runtime (`nds_capture/`)**:
  * Linked at **`0x02800000`** (`0x02800040` config block magic `'BFRC'`, `0x02804000` patcher trampolines, `0x02810000` `BifrostCapState`) — completely clear of 4 MB DS Main RAM, DTCM (`0x027E0000`), and DS BIOS/IPC (`0x027FF000`), while remaining within single-instruction ARM `BL` ±32 MB range from both Main RAM and ITCM (`0x01FF8000`).
  * `nds_capture/build/bifrost_capture.bin`: **`6,788 / 16,384 B`** (`.text`-only, zero `.data`/`.bss`/undef).
  * `tools/patch_nds_bifrost.py` auto-discovers and hooks `NNS_G3dGeSendDL`, `NNS_G3dGeBufferOP_N`, `MI_CpuSend32` (`0x0214D044`), `G3_MultMtx33/43` & `G3_LoadMtx43/44` (`0x0214A4DC..0x0214A530`), `GX_LoadTex` (`0x0214C544`), `GX_LoadTexPltt` (`0x0214C418`), `GX_EndLoadTex` (`0x0214C4D4`), and **304 inline ARM GX `STR` sites** (`0x04000400..0x04000580`, including conditional `ldrne`/`strne` in `G3i_*` and all 4 `SWAP_BUFFERS` writes) via CPSR-preserving, register-aliasing-safe trampolines (`15,868 / 49,152 B`).
* **Commercial GX Upgrades (`common/` + `pc_previewer/`)**:
  * Added `GX_CMD_BOX_TEST` (`0x70`), `GX_CMD_POS_TEST` (`0x71`), `GX_CMD_VEC_TEST` (`0x72`) to avoid stream desync on `.nsbmd` frustum culling.
  * Added 1-deep `tex_store` for `GX_MTX_MODE_TEXTURE` `PUSH`/`POP`/`STORE`/`RESTORE`, and per-batch `BifrostMtx4x4 proj` with orthographic auto-bypass (`p[11] == 0 && p[15] != 0`) so HUD/skybox geometry is not squished in 15:9 widescreen.
  * `sizeof(BifrostGxState) = 4,112 B <= 8,192 B`; `arm11_renderer/build/arm11_renderer.bin = 14,204 / 32,768 B` (`.text`-only, zero `.data`/`.bss`/undef); **7/7** host tests passing.
  * Raised `pc_previewer` limits (`BIFROST_PC_MAX_VERTS = 32768`, `BIFROST_PC_MAX_BATCHES = 2048`, `BIFROST_PC_TEX_CACHE_LEN = 256`).
* **Performance & Reliability Engineering**:
  * **CRC-16 & Packing**: Replaced bit-by-bit CRC-16 with a 4-byte-unrolled 256-entry `.rodata` LUT (`s_crc16_ccitt_lut[256]`) and unrolled 15-byte → 8-pixel packing + 4-word-unrolled ARM9 `memcpy`.
  * **Palette-First Burst Texture Sync**: O(dirty) 4 KB block bitmasks emit `pltt_dirty_mask` (`<= 96 KB`) before `tex_dirty_mask` (`<= 512 KB`); when `dirty_blocks >= 4` (course load), burst mode sends full ~61 KB `TEX_DELTA`-only bundles so 100% of palettes and textures sync in ~4 frames.
  * **Zero-Copy & Tear-Free Direct-to-`VRAM_A`**: When no `TEX_DELTA` is pending, `bifrost_cap_on_swap_buffers()` encodes `BIFROST_PKT_GXFIFO` (`0x01`) directly from `st->gx_words` into `VRAM_A` (`0x06800000`), skipping both `bundle_buf` and `vram_stage` copies. `bifrost_encode_vram_frame()` clears `vram_256x192[0] = 0` before encoding and writes the 8-pixel `BFR1` sync bar **last**, publishing frames atomically against VBlank.
  * **`pc_previewer` TCP Burst Drain Fix**: `tcp_poll()` now `break;`s after completing each frame (preventing overwrite of queued `TEX_DELTA` burst frames), `main.c` drains up to 16 queued TCP frames per display tick while executing `GXFIFO` once on the latest staged frame, and `bifrost_gl_present()` calls `glReadBuffer(GL_BACK); glFinish();` before `glReadPixels()` for deterministic `--dump-ppm` capture.
* **Verification Summary**:
  * Live `melonDS 1.1` (`BIFROST_EXT_RAM=1`) → TCP capture (v3, `JIT=true` & `JIT=false`): `Boot-to-3D = 21.3s`, **`65/65` unique frames CRC-16 OK** (0 mismatches), `packet_types = {0x05: 4, 0x01: 322}`, locked **`~29.6–30.0 GAME FPS`** on full 64,000 B frames (atomic sync bar hides mid-encode VBlanks so zero duplicate/torn frames are transmitted; `<= 25 KB` frames already complete inside 1 VBlank = 60 FPS).
  * Stress-tested rapid back-to-back TCP burst replay of `mkds_frames_v3` into `pc_previewer`: both `--aspect 15:9` (`400×240`, `sampled_uniq=1186`, `nonblack=95863/96000`, `tris=1946`, `batches=40`, `tex_cache=35`) and `--aspect 4:3` (`320×240` pillarbox, `sampled_uniq=1045`, `nonblack=76663/96000`, `tex_cache=41`) render crisp, full-color, textured *Mario Kart DS* (Waluigi, grass, red/white curb) with zero dropped palettes.
  * **Next Bottleneck**: Heavy race frames hit the `uint16_t` `64,000 B` single-frame `GXFIFO` payload cap (partially clipping distant karts/geometry) — directly addressed by Phase 4b static `NSBMD` display-list VBO caching.

### 8.12. Phase 4b — Static `NSBMD` Display-List Caching (`BIFROST_PKT_DL_DEF` & `GX_CMD_BIFROST_CALL_DL`)
* **Root Cause Probed via GDB**: On live *Mario Kart DS* attract-mode race frames, `NNS_G3dGeSendDL` was invoked ~75×/frame (`dl_calls = 11,315` over 150 swaps) submitting **~115–120 KB/frame** of mostly static display lists (54 unique `(src_addr, size)` pairs in a 64-call snapshot, max single DL `7,456 B`), causing `32,584` cumulative overflows against the `64,000 B` single-frame cap and capping throughput at ~30 FPS.
* **Protocol & Freestanding Cache (`common/include/bifrost_dl_cache.h`, `common/src/bifrost_dl_cache.c`)**:
  * Added **`BIFROST_PKT_DL_DEF` (`0x06`)** with 16-byte `BifrostDlDefHeader { dl_id, flags, total_bytes, chunk_offset, chunk_bytes, reserved }` supporting back-to-back 4-byte-aligned records, multi-chunk assembly, in-place reuse, pool compaction via sorted-offset `memmove`, and `BIFROST_DL_DEF_FLAG_CLEAR_ALL`.
  * `BifrostDlCache`: 256 slots, 512 KB flat arena, `32,768 B` max single DL, zero `malloc`/`stdio`/writable globals.
  * Added virtual 1-param opcode **`GX_CMD_BIFROST_CALL_DL` (`0xFE`)** and `bifrost_gx_execute_batched_cached()` in `common/src/bifrost_gxfifo.c` (direct slot lookup with recursion depth guard `< 2`, zero link dependency on `bifrost_dl_cache.o` so `arm11_renderer/Makefile` stays untouched and `sizeof(BifrostGxState)` stays **`4,112 B <= 8,192 B`**).
* **ARM9 Sender Cache (`nds_capture/`)**:
  * Replaced unused 98 KB `vram_stage` with a 384 KB `dl_stage_buf` snapshot buffer and 256-slot hash/LRU table (`head 8 + mid 4 + tail 4` words + `byte_len`). Never caches DTCM (`0x027xxxxx`) stack buffers or `< 24 B` / unaligned lists.
  * Priority scheduler in `bifrost_cap_on_swap_buffers()`: (1) palette-first `TEX_DELTA` burst (`dirty_blocks >= 4`), (2) `BIFROST_PKT_DL_DEF` (burst when overflowing frame budget, inline for 0-frame latency otherwise), (3) 1-slot background trickle every 8th frame when `gx_bytes < 20 KB` (re-validating `fast_dl_hash` first) for reconnect resilience, and (4) zero-copy `BIFROST_PKT_GXFIFO` (`0x01`) fast path on all other frames.
  * Built cleanly at **`9,392 / 16,384 B`** (`6,992 B` spare, `.text`-only, zero `.data`/`.bss`/undef); `arm11_renderer.bin = 14,424 / 32,768 B`.
* **Measured *Mario Kart DS* Results (`melonDS 1.1` → `pc_previewer`)**:
  * **Host Tests**: **8/8 PASS** (new test covers multi-chunk upload, `BUNDLE(DL_DEF + CALL_DL)` exact vertex/batch parity, self-call recursion guard, and `CLEAR_ALL`).
  * **Live Telemetry (`mkds_frames_v4`, `JIT=true`)**:
    * `Boot-to-3D = 22.11s`, **`640` unique frames in `642` VBlanks (`58.00` overall / `58.49` steady-state GAME FPS)**, up from `29.62 FPS` in v3.
    * Steady-state payload (`fid >= 20`): `min = 4,400 B`, **`median = 6,432 B`**, **`avg = 6,032 B`**, `p95 = 7,952 B`, `max = 17,024 B` (down **~10×** from `64,000 B` cap and **~20×** from raw ~120 KB!).
    * Course-load sync: 4 `TEX_DELTA` frames (`fid=0..3`) + 2 `DL_DEF` frames (`fid=4..5`), then `552` zero-copy `0x01` frames vs. `88` `0x05` bundle/trickle frames; **`80/80` CRC-16 OK** (0 mismatches).
  * **Visual Renders (`pc_previewer`)**: Both `400×240` (`15:9`, `tris=4715`, `batches=66`, `tex_cache=53`, `dl=62`, `payload=6432B`) and `320×240` (`4:3` pillarbox) render **all 8 karts and drivers completely untruncated** (Mario, Luigi, Bowser, Donkey Kong, Toad, Yoshi, Peach, and Waluigi — with Peach & Waluigi visibly revealed by the true 15:9 widescreen FOV!).

### 8.13. Phase 3 + Phase 4b Port to New 3DS ARM11 PICA200 (`arm11_renderer` & `TwlBg_n3ds`)
* **Portable PICA200 Texture Swizzler & 384 KB DL Arena (`common/`)**:
  * Added freestanding `bifrost_tex_swizzle_pica16()` in `common/src/bifrost_texture.c` converting linear `RGBA8` into PICA200 8×8 Morton Z-order 16-bit texels (`GPU_RGBA5551` for opaque/1-bit-alpha formats, `GPU_RGBA4` for `A3I5`/`A5I3`).
  * Lowered default `BIFROST_DL_POOL_BYTES` to `384 KB` (with `#ifndef` override) so `BifrostTexMemory` + `BifrostDlCache` fit cleanly together inside New 3DS VRAM Bank B's free upper region (`0x1F500000..0x1F5FAFFF`), while remaining >3× an entire *Mario Kart DS* race with in-place compaction.
  * Emitted explicit `bifrost_gxw_teximage_param(w, 0)` on Scenes `0..2` so switching back from `Textured Gallery` on a persistent `BifrostGxState` disables texturing cleanly.
  * Upgraded `ctr_harness/source/vshader.v.pica` to 3 attributes (`v0=pos`, `v1=color`, `v2=texcoord0`) and `ctr_harness/source/main.c` to stream `BifrostTriVertex` directly (36 B stride).
* **Verified New 3DS `arm11_renderer` Memory Map (`19,980 / 32,768 B`, zero `.data`/`.bss`/undef)**:
  * **AXI WRAM (`0x00202000..0x0022FFFF`)**: `0x00202000` `RTCom`/`PEEK32` (64 B reserved), `0x00202040..0x00202094` `BifrostStage4Telemetry` (preserving `0x00202040..0x00202080` NDS HUD offsets), `0x00202100` `BifrostPicaTexCache` (128 slots × 32 B), `0x00204000` `BifrostGxState` (`4,112 B`), `0x00206000` `BifrostDrawBatch[450]`, `0x0020F400` `batch_tex_slot[450]`, `0x00210000` `DECODE_TEMP` (`64 KB`), `0x00220000` `PAYLOAD_SCRATCH` (`64 KB`).
  * **VRAM Bank A Upper (`0x1F120000..0x1F2FDC00`)**: `0x1F120000` 512 KB 16-bit Morton texture pool, `0x1F1A0000` 64 KB command list, `0x1F1B0000` 576 KB VBO (`16,384` `BifrostTriVertex` = `5,461` tris, zero-copy execution target), `0x1F240000` Color RB (`0x5DC00`), `0x1F2A0000` Depth RB (`0x5DC00`, reused as 256 KB `RGBA8` decode scratch **before** `GX_MemoryFill`!).
  * **VRAM Bank B Free Top (`0x1F500000..0x1F5FAFFF`)**: `0x1F500000` `BifrostTexMemory` (~608 KB), `0x1F599000` `BifrostDlCache` (~389 KB).
* **Batched PICA200 Draw Pipeline (`arm11_renderer/src/stage4_renderer.c`)**:
  * Handles `BIFROST_PKT_GXFIFO (0x01)`, `TEX_DELTA (0x02)`, `BUNDLE (0x05)`, and `DL_DEF (0x06)` with recursive sub-packet dispatch; burst frames that only update textures/DLs re-render the previously staged `GXFIFO` payload seamlessly.
  * Runs a pre-clear texture upload pass (flushing `TWLBG_FLUSH_DCACHE_THUMB` per uploaded texture) before `GX_MemoryFill`, then renders all batches with lazy state updates for per-batch projection (`bifrost_gx_build_pica_projection`), `FACECULLING_CONFIG`, `DEPTH_COLOR_MASK`, `FRAGOP_ALPHA_TEST` (`GREATER 0`), `COLOR_OPERATION`/`BLEND_FUNC` (`SRC_ALPHA`/`1-SRC_ALPHA`), `TEXUNIT0`, and `TexEnv0` (`MODULATE` / `DECAL` via `GPU_INTERPOLATE`).
* **Verification**:
  * Host tests: **9/9 PASS** (added `test_pica16_morton_swizzle()` covering Morton Z-order, `RGBA5551`/`RGBA4` packing, and 4bpp/`A3I5` round-trip).
  * Builds: `arm11_renderer.bin` **`19,980 / 32,768 B`** (`12,788 B` spare, `.text`-only, zero `.data`/`.bss`/undef), `dumps/TwlBg_n3ds_bifrost.cxi` (`1,307,648 B`, BLZ OK, `RTCom` inner plugin intact), `nds_capture`, `nds/project-bifrost.nds`, `ctr_harness/ctr_harness.3dsx`, and WSL + Windows `pc_previewer` all clean `-Werror`.
  * **Next step before physical New 3DS test**: check `nds-bootstrap` Extended RAM address compatibility (`0x02800000+`) and deploy `dumps/TwlBg_n3ds_bifrost.cxi` + `dumps/mkds_bifrost.nds` for live hardware testing.
* **`nds-bootstrap v2.4.2` Extended RAM Map Audit & Relocation (`0x02800000` → `0x02400000`)**:
  * Audited upstream `DS-Homebrew/nds-bootstrap` `v2.4.2` (`retail/common/include/locations.h`, `bootloaderi/source/arm7/hook_arm9.c`, `bootloader/source/arm7/main.arm7.c`) matching `I:\_nds\release-bootstrap.ver` (`Release v2.4.2`).
  * **Critical collision avoided**: In `nds-bootstrap`, `0x02800000` (aliased to `0x0C800000`) is the **exact start of `ROM_LOCATION_DSIMODE` / `CACHE_ADRESS_START_DSIMODE`**, and in DS mode `0x02400000` (`0x0C400000`) is the start of the ROM cache.
  * **Verified safe window in DSi mode** (TWiLight Menu++ per-game **`Run in: DSi mode`** + **`ARM9 CPU Speed: 133 MHz (TWL)`**):
    * `0x02000000..0x023FFFFF`: Game 4 MB DS Main RAM
    * **`0x02400000..0x0267FFFF` (2.50 MB)**: **Unused & safe** — relocated `nds_capture` code (`0x02400000`), config (`0x02400040`), trampolines (`0x02404000`), and `BifrostCapState` (`0x02410000..~0x025C2000`), leaving **~760 KB headroom**.
    * `0x02680000..0x027FFFFF`: `nds-bootstrap` cardengine, cheat engine, cache tables, headers.
    * `0x0C800000..0x0DFFEFFF` (`0x02800000+`): `nds-bootstrap` DSi-mode ROM cache.
  * Rebuilt `nds_capture/build/bifrost_capture.bin` (`9,392 / 16,384 B`, VMA `0x02400000`, `.text`-only, zero `.data`/`.bss`/undef), re-patched `dumps/mkds_bifrost.nds` (`33,554,432 B`, CRC `0x6E83`), and verified via headless `melonDS` smoke test (`Boot-to-3D = 21.70s`, `478 / 480` VBlanks, `median = 6,432 B`, `avg = 5,673 B`, `30/30` CRC-16 OK).
* **Real New 3DS Hardware Bring-Up Fixes (`nds-bootstrap v2.4.2` MPU & `TwlBg_n3ds` Bank A Collision)**:
  * **MKDS `PC: 0212D394` → `PC: 027FDCA2`**: Booting NTR MKDS (`unitCode = 0x00`) without TWiLight Menu++ `Run in: DSi mode` left `nds-bootstrap`'s ROM cache at `0x02400000`, so `bifrost_cap_init()` zeroed preloaded `sound_data.sdat` (`NNS_SndArcInit` left `*(0x0217DEA4) == NULL`). Enabling `Run in: DSi mode` moved FAT/FNT to Shared WRAM `0x03700000` (`fntFatCached`), exposing a second bug: `patch_nds_bifrost.py` wrote `0x0200002F` (16 MB), missing `nds-bootstrap v2.4.2`'s `findMpuDataOffset()` signatures (`0x0200002D` / `0x0200002B`), so Region 1 was never expanded to 32 MB (`0x02000031`). Fixed by patching MPU Region 1 literals to **`0x0200002D`** (8 MB, covering `0x02000000..0x027FFFFF` in `melonDS` and matching `nds-bootstrap`'s primary `mpuInitRegion1Data1`).
  * **ARM11 `TwlBg_n3ds` Scene 3 Crash (`PICA_TEX_POOL_VA`)**: `0x1F120000` risked colliding with `TwlBg_n3ds`'s live VRAM Bank A allocations. Disassembled `TwlBg_n3ds`'s VRAM arena allocator (`0x0010433A`), which stores live bounds at `0x0012BDD8`/`0x0012BDDC` (Bank A) and `0x0012BE30`/`0x0012BE34` (Bank B). Updated `arm11_renderer/src/stage4_renderer.c` (`20,196 / 32,768 B`) to: (1) size the texture pool dynamically above live `Bank A lo` + 4 KB guard (fallback `0x1F220000`, 128 KB; `CMD` `0x1F1A0000` 32 KB; `VBO` `0x1F1A8000` 486 KB), (2) flush `PICA_DEPTH_VA` scratch after `bifrost_tex_swizzle_pica16()`, (3) match `citro3d`'s `GPUREG_TEXUNIT_CONFIG` masked write + `GPUREG_TEXUNIT0_SHADOW` (`0x008B`), and (4) log `bank_a_lo/hi`, `bank_b_lo/hi`, `stage_marker` (`1..7`), and `tex_pool_va/size` at `0x00202098..0x002020B0` (wired into `nds/` `PEEK32` presets `16..19`). Also upgraded `ctr_harness/source/main.c` to test all 5 scenes (including textured Scenes 3 & 4 via 32-slot `C3D_Tex` cache).
  * Note: Luma3DS v13.3.2 does not generate `luma/dumps/arm11/` crash dumps for `TWL_FIRM` `TwlBg` exceptions, so the live `stage_marker` + `BankA Lo/Hi` `PEEK32` telemetry and `ctr_harness.3dsx` provide hardware visibility without blind guessing.
* **Forensic `TwlBg_n3ds.cxi` Disassembly: `ExpHeap` & 1 MB Unused AXI WRAM Stabilization**:
  * Disassembly of `0x00102970` → `0x00104332` → `0x00111DA4` → `0x00104500` proved that `TwlBg_n3ds` manages VRAM with Nintendo **`nn::fnd::ExpHeap`** (`'EXPH'` = `0x45585048`), NOT `FrameHeap` (`0x0010433A` is only `FrameHeap::Alloc` for sleep-mode backup `0x0012A95C`):
    * Bank A wrapper `0x0012BDB8` (`ExpHeap` at **`0x0012BDD0`**): `0x1F000000..0x1F300000` (3 MB).
    * Bank B wrapper `0x0012BE10` (`ExpHeap` at **`0x0012BE28`**): `0x1F300000..0x1F4FD800` (explicitly carving out `0x1F4FD800..0x1F5FFFFF` outside Bank B's heap).
    * Third `ExpHeap` at `0x0012A4E8` (`0x0030083A`): `0x1F5FFC00..0x1F600000` (1 KB).
    * `ExpHeap + 0x18` = `heap_start`, `+0x1C` = `heap_end`, **`+0x24` (`0x0012BDF4` / `0x0012BE4C`) = `free_list.head`** (each free block: `u16 magic == 0x4652 ('FR')`, `u32 size` at `+4`, `u32 next` at `+12`). The earlier reads at `0x0012BDD8`/`0x0012BDDC` were internal child-list pointers.
  * **1 MB CPU-cached AXI WRAM (`0x00200000..0x002FFFFF`) is completely unused by `TwlBg_n3ds`**: outer boot (`0x00300142..0x00300150`) zeroes every byte, and full `.text` scan shows zero references except stock `RTCom` `0x00201000` (repointed to `0x00100621`).
  * **Stabilized `arm11_renderer` memory map** (0 bytes written to VRAM Bank B; Bank A strictly inside `8bb0f8b`'s proven-safe `0x1F200000..0x1F2E3FFF` window; `-DBIFROST_DL_POOL_BYTES=196608u` = 192 KB DL pool):
    * AXI WRAM: `0x00202000` `RTCom`/`PEEK32`, `0x00202040` `TELEM` (`0x00202098..0x002020A4` now report `bank_a_free_va/sz`, `bank_b_free_va/sz` from a bounded read-only `ExpHeap` walk), `0x00202100` `PICA_TEX_CACHE`, `0x00204000` `GX_STATE`, `0x00206000` `BATCH_BUF[450]`, `0x0020F400` `batch_tex_slot[450]`, `0x00210000` `DECODE_TEMP` (64 KB), `0x00220000` `PAYLOAD_SCRATCH` (64 KB), **`0x00230000` `BifrostTexMemory` (622,620 B)**, **`0x002C9000` `BifrostDlCache` (201,740 B)**.
    * VRAM Bank A: `0x1F200000` Color RB (`0x5DC00`), `0x1F260000` Depth RB (`0x5DC00`, pre-clear 256 KB decode scratch), `0x1F2C0000` VBO (`2,700` verts, 97,200 B), `0x1F2D8000` 16-bit Morton texture pool (32 KB), `0x1F2E0000` command list (16 KB).
  * Restored `GPUREG_TEXUNIT_CONFIG` init write to `0x00011000u` (matching `8bb0f8b`), fixed `GPUREG_PRIMITIVE_CONFIG` to two clean masked writes, exposed `FreeA Va/Sz` / `FreeB Va/Sz` / `StageMrk` as `PEEK32` presets `16..20`, and fixed the `nds/arm9` HUD FPS oscillation (`140`/`0`) by recomputing FPS only when a fresh `(swap_frames, crc_ok_cnt)` telemetry pair arrives.
* **Hardware-Verified Textured 240p Milestone (Physical New 3DS, Zero Crashes, `97–100%` CRC)**:
  * `ctr_harness/ctr_harness.3dsx` (with depth-sign aligned to `0.5f * rz - 0.5f * rw`) verified all 5 scenes including all 7 DS texture formats cleanly in Azahar.
  * Added live `[START]` Stage Gate (`G0:CLR-ONLY`, `G1:CPU-ONLY`, `G2:3D-NOTEX`, `G3:FULL-3D`) + 4 Top-Screen `GX`/link/postcode LEDs + peak spin tracking in `arm11_renderer/src/stage4_renderer.c` and atomic sync-bar-last `VRAM_A` DMA in `nds/arm9/source/main.c`. Defaulted `tools/deploy_sd.py` to deploy `dumps/TwlBg_n3ds_bifrost.cxi` when present (`--no-twlbg` opts out).
  * **Proven crash root cause & fix (`RTCom` `PEEK32`)**: Photo evidence showed `P3D: 4008636142` (`0xEEEEEEEE` = `.L_err`) and crash on `e=9` (`TELEM_HI`). Added a 12-byte bounds + alignment guard in `arm11_plugin/src/plugin.s` (**`252 / 252 B`** exact fit: `(addr >> 12) == 0x202`, `bics r2, #3`, preserving `r0`) plus step-4 address echo verification in `nds/arm7/source/main.c`. Zero crashes past `rx=1550+` with `[A]` active.
  * **Proven flicker/CRC root cause & fix (`svc 0x52` D-cache invalidation)**: Calling `TwlBg_n3ds`'s built-in `svcInvalidateProcessDataCache` (`svc 0x52`) wrapper at **`0x001127F9`** over `lgy_va` before decoding `BFR1` completely eliminated raw-data flickering and raised `CRC` from `56–72%` → **`97–100%`** on Scenes 1 & 4 (`56–57 fps`) and **`91–99%`** on Scene 5 (`52–55 fps`), with all 7 DS texture formats rendering cleanly at native 240p (`PSC=5266`, `P3D=8273`, `PPF=7259`).
  * **Exact hardware-measured `TwlBg_n3ds` `ExpHeap` free bounds**:
    * **Bank A free**: **`0x1F1F5A10 .. 0x1F300000`** (`0x0010A5F0` = **`1,065.5 KB`**) — confirms our earlier `0x1F1A0000` layout overlapped live `TwlBg` Bank A allocations.
    * **Bank B free**: **`0x1F428210 .. 0x1F4FD800`** (`0x000D55F0` = **`853.5 KB`**) — completely untouched and available for MKDS-scale VBO + Morton texture pool.
  * **Deferred minor quirk**: Rapid scene switching + `[SELECT]` polling can rarely trigger a non-fatal Top-Screen freeze (`LEDs = Green, Red, Green, Green` → black screen with single row of `VRAM_A` pixels; recovers immediately via `HOME` + resume). Tracked in `TODO.md`.
  * **MKDS-scale expansion, two-step `svc 0x52` & formal `ExpHeap::Alloc` (hardware-verified on physical New 3DS)**:
    * Added `bifrost_peek_morton_rgba8_header()` in `common/src/bifrost_protocol.c` so `bifrost_swap_hook()` invalidates only the first `0x2000` B (8 KB) Morton band to peek the 16-byte header, then invalidates only the exact Morton bands spanned by `hdr.payload_len` (cutting `svc 0x52` work 12×–24× on small frames). Hardware confirmed `CRC` spends most time at `100%` (range `97–100%`) across Scenes `1`, `4`, and `5`.
    * **Formal `ExpHeap::Alloc` VRAM reservation (fixed `HOME` menu freeze)**: Writing directly to unallocated Bank B free space (`0x1F42A000..0x1F4FCFFF`) collided with `TwlBg`'s `HOME` menu allocation. Replaced all hardcoded Bank A/B VAs with formal one-time calls to `TwlBg_n3ds`'s `ExpHeap::Alloc` wrapper at **`0x0011045D`** (`align = 0x80`, Bank A `0x0012BDB8`: `375 KB` Color RB, `375 KB` Depth RB, `32 KB` CmdList, `240 KB` TexPool stepping down to `192/128/64 KB`; Bank B `0x0012BE10`: `512 KB` VBO = `14,560` verts / `4,853` tris stepping down to `384/256 KB`, leaving **`~341 KB` officially free in Bank B `ExpHeap` for `HOME` menu**). `FreeA/B Va/Sz` now report remaining free space after allocation.
    * **Hardware verified**: `HOME` menu open/resume works repeatedly with zero freezes across Scenes `1`, `4`, and `5`. *(The rare black-screen + single-row-of-pixels state triggered by rapid scene+`[SELECT]` switching still recovers cleanly via `HOME` and remains deferred in `TODO.md`.)*
    * **Codename**: The patched *Mario Kart DS* test ROM is now codenamed **`loki.nds`** (deployed via `tools/deploy_sd.py` to `<SD>/roms/nds/loki.nds`).
  * **`nds-bootstrap` `Hi-Heap guard` & First `loki.nds` Native-240p 3D Boot on Physical New 3DS**:
    * `tools/patch_nds_bifrost.py` now scans and rewrites `OS_InitArena`'s hi-heap literal (`0x023E0000` → `0x023DF000`, at `0x0200F148` in MKDS) so `nds-bootstrap v2.4.2`'s `patchHiHeapPointer()` does not expand MKDS's main arena heap to `0x027C0000` over our `0x02400000..0x025C2000` capture runtime.
    * **Hardware result on physical New 3DS (`loki.nds`, DSi mode + 133 MHz TWL)**: Zero ARM9 crash; MKDS booted cleanly into the demo race, switched the 3DS Top Screen to native 240p, and rendered semi-transparent black kart shadow volumes moving accurately with the 3D camera while `NSBMD` track/kart meshes were missing — followed by ~10 seconds of black screen, then a solid navy blue Top Screen where ARM11 `TwlBg_n3ds` froze (`HOME` and `Power` unresponsive) while DS ARM9/ARM7 continued running MKDS gameplay inputs and music in the background.
  * **Stage A — ARM11 PICA200 Freeze Fix & 6-LED Diagnostics (`16a2cfc`, Hardware-Verified)**:
    * Audited `stage4_renderer.c` and `bifrost_dl_cache.c` and fixed three proven bugs: (1) mid-frame `BifrostPicaTexCache` reset clearing live slot metadata (`vram_va = 0` → `PA = 0xF9000000`), replaced with a bounded single reset+retry pass and Stage 4 VRAM bounds guard; (2) `32 KB` command-list overflow silently dropping `GPUREG_FINALIZE (0x0010)`, fixed by allocating `64 KB` (`16,384` words, fallback `32 KB`) and cleanly breaking out of the batch loop at `clen + 128 > cmd_max_words`; (3) bounded eviction + orphan-chunk skipping in `BifrostDlCache`. Expanded the Top-Screen diagnostic bar to 6 LEDs (`LED 0..5`) and enabled `BIFROST_CAP_CFG_FLAG_DIAG` on `loki.nds`.
    * **Hardware result**: Ran **10+ minutes with zero crashes** (`LED 0, 1, 2` solid green, `LED 4` cyan→green); `LED 5` stayed **solid gray**, proving zero palettes and zero textures had arrived over `LGYFB1`.
  * **Stage B — 180° Projection Orientation Fix & `LGYFB1` Tunnel Integrity (Hardware-Verified on Physical New 3DS)**:
    * Fixed `load_pica_tilted_projection()` in `arm11_renderer/src/stage4_renderer.c` and `ctr_harness/source/main.c` from `(-ry, rx)` → `(ry, -rx)`, matching `citro3d` `<Mtx_PerspTilt>` disassembly (`GX_TRANSFER_FLIP_VERT(0)`, determinant `+1`).
    * Added consecutive `(frame_id, pkt_type, payload_len)` dedup in `bifrost_swap_hook()`, cached `96 KB` `vram_stage` in `nds_capture`, `REG_MASTER_BRIGHT_A` (`0x0400006C = 0`) + `DISPCNT` bit 7 (Forced Blank) clearing, VBlank/scanline-safe publication (`REG_VCOUNT 195..240` after MKDS's VBlank IRQ), 2-VBlank hold on `TEX_DELTA`/`DL_DEF` bursts, and a rotating 4-frame trickle (`DL <= 32 KB` → Palette 4 KB → Texture 4 KB → fast `GXFIFO`).
    * **Hardware result**: **First right-side-up, full-color textured *Mario Kart DS* at native 400×240 on physical New 3DS** with **`LED 0, 1, 2, 4, 5` all solid green from race start**. Identified next Stage C fixes: individual textures render vertically flipped (`dy = (h - 1) - y`), ~half the textures thrash/render shaded white because `240 KB` Bank A TexPool is smaller than one MKDS race frame, and blind FIFO DL eviction pops active meshes. *(Deferred: ~10–15 FPS soft-float Stage 1 bottleneck and sleep-mode lid-close black screen on wake.)*
  * **Stage C — Texture V-Flip, True LRU DL Cache & Dual-Bank `432 KB` TexPool (Hardware-Verified on Physical New 3DS)**:
    * Flipped destination Y (`dy = (height - 1u) - y`) in `bifrost_tex_swizzle_pica16()` to match PICA200's bottom-up `V` origin (fixing upside-down textures/faces).
    * Upgraded `BifrostDlCache` eviction from blind FIFO to true LRU (`last_used` / `access_tick` updated on allocation, chunk write, and every `GX_CMD_BIFROST_CALL_DL` hit).
    * **Hardware regression avoided (`RGB565` RB)**: Switching Color RB from `RGBA8` → `RGB565` stalled `GX_BUSY_PPF` (`LED 2 = RED`, raw noise on `left_fb`) on `TwlBg_n3ds`'s `GX_DisplayTransfer` (`IN=RGB565 -> OUT=RGB8`). Restored proven `RGBA8` Color RB (`375 KB`) and instead reached **`432 KB`** via a dual-bank `ExpHeap::Alloc` pool: **`240 KB` Bank A + `192 KB` Bank B spill pool** (leaving `~149.5 KB` free in Bank B).
    * **Hardware result**: Small MKDS course renders right-side up with properly oriented textures and stable visuals (`LED 0, 1, 2, 4, 5` solid green), and **`HOME` menu open/resume works cleanly** with `~149.5 KB` Bank B headroom. Larger courses still exceed `432 KB` (slow/incomplete streaming and some shaded-white fallbacks — deferred until after Stage D performance work).
  * **Stage D.1 — ARM32 Hardware VFPv2 & `GXFIFO` Hot-Loop Cleanup (Hardware-Verified on Physical New 3DS)**:
    * Replaced per-vertex `fdiv` UV normalization with an 8-entry reciprocal LUT (`k_inv_tex_dim[8]`), removed software `n % 3u` (`__aeabi_uidivmod`), replaced the 40-case `bifrost_gx_cmd_param_words()` switch with a 256-byte `.rodata` LUT, and added NOP early-break in `execute_stream_internal()`.
    * Switched `bifrost_gxfifo.o`, `bifrost_protocol.o`, and `bifrost_texture.o` to **ARM32 + Hardware VFPv2 (`-marm -mthumb-interwork -mfpu=vfp -mfloat-abi=softfp -O2`)**, keeping `stage4_renderer.o` (`0x0012F000` entry) and `bifrost_dl_cache.o` in Thumb-1 (`210` VFPv2 compute insns, zero `__aeabi_f*`/`__aeabi_uidivmod` in `bifrost_gxfifo.o`, `25,468 / 32,768 B`).
    * **Hardware result**: Noticeably smoother Top Screen with zero crashes, still `< 30 FPS` and `LED 3` still mostly Blue (Stage 1 CPU vertex transform / VBO write bandwidth bound).
  * **TwlBg_n3ds Timing Audit & Two-Phase Cooperative Time-Sliced Pipeline (Hardware-Verified on Physical New 3DS)**:
    * **Proven `TwlBg_n3ds` execution constraints** (documented in `docs/twlbg_n3ds_ref.c`):
      * Clock speed = **`268 MHz` (1× Old 3DS speed)** (`ClkTick = 0x009B4576` = `10,175,862` ticks for 1M ~10-cycle loop iterations, matching `ExHeader Flag1 = 0x00`); CPU affinity = **Core 0 only** (`Flag0 = 0x04`, `AffinityMask = 0b01`).
      * `svcCreateEvent` (`0x0011386C`) returns `0xC8601801` (`RD_LIMIT_REACHED`, Event quota full at boot), and calling `svcCreateThread` (`0x00118844`) during live DS execution immediately hard-freezes `TwlBg` (even on Core 0 `proc_id = -2`, `prio = 0x3E`, stack `0x002FE000`).
      * Exact hardware-measured budgets on `project-bifrost.nds` `G3`: inside `bifrost_swap_hook` (`0x00106090`, during the `4.51 ms` DS VBlank), **`2.5 ms` is the scroll-free ceiling** (`3.0 ms` scrolls; baseline `G3` = `1.42 ms`). Inside `TwlBg`'s post-frame callback **`0x00127324`** (invoked by `0x00103EEC` @ `0x00111E86` at the start of the `12.20 ms` DS active-scanline idle period), **`4.0 ms` and `6.0 ms` both ran at `57 FPS`, `95% CRC`, `0` scrolls for ~3 minutes straight** (`8.0 ms` hit a black screen after ~30s, recovered via `HOME`).
    * **Two-phase cooperative split (`26,956 / 32,768 B`, `10/10` host tests)**:
      * Added resumable `bifrost_gx_execute_batched_cached_sliced()` in `common/src/bifrost_gxfifo.c` (yielding cleanly only at top-level `depth == 0`, never mid-`CALL_DL`, so `DL_DEF` pool compaction cannot invalidate live pointers; bit-exact parity verified in `tests/test_runner.c`).
      * **Two critical hardware findings solved during bring-up**:
        1. **`LGYFB1` `BFR1` read window**: Moving `LGYFB1` `BFR1` header peek/decode into `0x00127324` (`0x00111E86`, after `0x00103DF2` `svcClearEvent` and `0x00103E18` `0x00106480` LCD VSync wait) returned `BIFROST_ERR_NO_SYNC (-3)` (`0% CRC`) on 100% of frames (`CbLast = 0x119A` = `16.8 µs`). Moving `BFR1` ingest back into `bifrost_swap_hook` (`0x00106090`) immediately restored **`60 FPS`, `100% CRC`, `St = 0 (OK)`**.
        2. **Non-zero stock `0x00127324` callback (`0x00101095`)**: Disassembly of `0x001001D2` proved `TwlBg_n3ds` initializes `0x00127324` to non-zero `0x00101095` (`bx lr`) via `0x00101638`. Re-installing only when `*(u32*)0x00127324 == 0` allowed `0x00127324` to revert after boot (`CbLast = 0xE2000000`); re-installing whenever `cur_cb != self_cb` immediately restored live 3D rendering!
      * **Hardware result on `project-bifrost.nds` & `loki.nds`**: `project-bifrost.nds` renders cleanly (`PEEK32` presets `21..24` renamed to `CbPeak`, `Yields`, `CbLast`, `RndFrm`). On *Mario Kart DS* (`loki.nds`, Cheep Cheep Beach & Desert Hills), **the DS game ran unimpeded at full 60 FPS** while the Top Screen decoupled asynchronously at ~5 FPS on Desert Hills, though periodic vertical scrolling / `LGYFB` desyncs still occurred under heavy 8-kart load.
  * **DS-VBlank Deadline Anchor, `0x00106480` Phase-Drift Root Cause & Scroll-Free MKDS Milestone (Hardware-Verified on Physical New 3DS)**:
    * **Root cause proven by slow-motion LED telemetry + `TwlBg_n3ds` disassembly (`0x00111DC0` → `0x00103D10` → `0x00106480` → `0x00103EEC`)**:
      * After optimizing VBlank (`bifrost_unpack_morton_rgba8_payload` unrolled 8-px Morton row unpack, header-only duplicate short-circuit, deferred `CRC-16`/`TEX_DELTA`/`DL_DEF`, 1-flush LEDs -> `SwPeak = 0.567 ms` / `SwLast = 0.546 ms` on `project-bifrost.nds` Scene 5) and post-frame slicing (pointer-free 3-level mid-`CALL_DL` yielding every 32 cmds, 8-row-band texture decode+swizzle in `16 KB` cached AXI WRAM `0x002FB000`, single-pass ARM32 `-O2` DL compaction), `loki.nds` Desert Hills vs. 7 CPUs **still** scrolled with `LED 0` solid Green (`SwLast <= 2.50 ms` and `CbLast <= 6.00 ms` on every frame!).
      * Disassembly of `0x00103E18` (`bl 0x00106480`) proved `TwlBg_n3ds` blocks on **both 3DS LCD VSync counters (`PDC0` + `PDC1` at `0x0012CB80 + 16/20`) *between* `bifrost_swap_hook` and `bifrost_post_frame_cb` (`0x00127324`)**. Because DS PPU (`59.8261 Hz` = `4,481,520` ticks/frame) and 3DS LCD (`~59.8324 Hz` = `~4,481,050` ticks/frame) are not phase-locked (drifting across a full `16.715 ms` beat cycle every ~2.6 minutes), `0x00106480` periodically wakes up late in the DS frame or *after* the next DS VBlank has already fired — so timing `bifrost_post_frame_cb` from `t_cb_start` pushed `TwlBg` past DS VBlank even while `CbLast < 6.0 ms`.
      * Disassembly of `0x00111DD6 → 0x00103E70 → 0x00112760` proved `TwlBg_n3ds` itself records the exact `svcGetSystemTick()` DS `LGYFB` wakeup timestamp at **`0x0012A4B8`** (`0x0012A480 + 0x38`), and `0x00103E88`/`0x00103DF2` (`svc 0x19` `svcClearEvent`) proved `*(u32*)(*(u32*)0x0012A4B4)` is a sticky manual-reset `lgyfb_event` handle safe to poll non-consumingly via `svcWaitSynchronization1(h, 0LL)` (`0x00110A88`, ARM32 `r0 = h, r2 = 0, r3 = 0`).
    * **Implemented safety net (`30,316 / 32,768 B`, `2,452 B` spare, `11/11` host tests)**:
      * Bounded all `bifrost_post_frame_cb` work against **both** local callback budget (`4.00 ms`) **and** `0x0012A4B8` DS-VBlank deadlines (`14.00 ms` soft slice cutoff, `11.00 ms` heavy cutoff before `P3D` draw or any `DL_DEF` record), plus instant `~0 µs` yield whenever `lgyfb_ready_now()` (`svc 0x24`) reports the next DS frame has already signaled.
      * Made the 6 diagnostic LEDs permanently visible once enabled, added `LED 0` Cyan pulse on late-VSync skips + permanent sticky Orange/Red/White breach flags, and added `PEEK32` presets `SwPeak`/`SwLast`/`SpanPk`/`LateSkp` (`0x002020F8..0x00202104`).
    * **Hardware result on physical New 3DS (`loki.nds` Desert Hills vs. 7 CPUs + attract demo)**: Completed a **full 8-kart race plus 5+ additional minutes of continuous demo courses (~8+ min = 3+ full beat cycles) with ZERO vertical scrolls, ZERO `NO_SYNC` desyncs, ZERO crashes, and working `HOME` suspend/resume**.
    * **Next bottlenecks observed during the scroll-free run**: (1) `LED 3` stayed mostly Purple (`PIPE_STAGE_TEX` re-swizzling textures due to global `tex_gen++` invalidation on 4 KB trickle packets); (2) late-drawn karts/Mario stayed white once the `432 KB` TexPool filled; (3) multi-frame `ps->ingest_active` holds on the single `BFR1_DECODE_TEMP_VA` buffer dropped back-to-back initial course-load bursts into slow background trickle (brief wireframe at race start); (4) `arm11_renderer.bin` is at `30,316 / 32,768 B` — `.rodata` audit confirmed `0x00394000..0x003CD374` (`228 KB`) is exclusively unmapped outer `DsFatalError` bitmaps and `0x00100000..0x001FD800` is mapped, providing an easy `32 KB → 64 KB` expansion path when needed.
  * **Stage D.2a — Compact `24 B` Vertices, Per-4KB-Block Dirty Texture Tracking & `560 KB` Dual-Bank TexPool (`0544b5d`, Hardware-Verified)**:
    * Compacted `BifrostTriVertex` `36 B → 24 B` (`uint8_t r, g, b, a` scaled by `1/255` in `vshader.v.pica`, `GPUREG_ATTRIBBUFFERS_FORMAT_LOW = 0x000007DB`, stride `24`), shrinking Bank B VBO `512 KB → 384 KB` while raising triangle capacity `4,853 → 5,461` tris and expanding dual-bank `TexPool` **`432 KB → 560 KB`** (`240 KB` Bank A + `320 KB` Bank B, preserving `~149.5 KB` Bank B free for `HOME`).
    * Replaced global `tex_gen`/`pltt_gen` cache wipes with per-4KB-block dirty overlap invalidation (`bifrost_tex_overlaps_dirty` / `bifrost_tex_clear_dirty`), cooperative 8-row-band in-place dirty refresh, best-fit stale-slot reuse (`> 4` frames old), cached `inv_tex_w`/`inv_tex_h`, and `GX_CMD_NORMAL` `light_mask != 0` early-out (`32,440 / 32,768 B`, `11/11` host tests).
    * **Hardware result**: `project-bifrost.nds` hit **solid 60 FPS + 100% CRC** across all 5 scenes (`CbPeak = 1.85 ms`, `SwPeak = 0.57 ms`, `SpanPk = 13.76 ms`). `loki.nds` became **playable on the Top Screen for the first time** (~15 FPS Desert Hills vs. 7 CPUs, ~30 FPS Baby Park), Mario & late 2D textures loaded cleanly, and steady-state `LED 3` Purple texture thrash disappeared completely (leaving CPU `GXFIFO` `Blue` as the main per-frame cost, plus a periodic multi-frame lag hitch every ~0.5–0.8 s).
  * **`64 KB` Renderer Code Cave (`1e3a0c3`), Late-VSync Trap Discovery & `0x00103E18` Pre-VSync Render Slice Fix (Hardware-Verified)**:
    * **Stage 1 (`222b9ca`) — Eliminated 9–11 frame `DL_DEF` stall**: Color-coded `LED 3` pre-stage skip/yield probe + 60 Hz Black/White `LED 6` frame toggle proved on MKDS Character Select that 9–11 frames of the hitch were **`Black x9..11`** (`BIFROST_PKT_DL_DEF` trickle packets refusing to execute inside the overly conservative `11.00 ms` `DS_FRAME_HEAVY_DEADLINE_TICKS` window and stalling all rendering). Moving `DL_DEF` to the soft deadline eliminated `Black x9..11`, leaving a smaller periodic **`RED`** (`>= 14.50 ms` post-VSync deadline skip).
    * **Stage 2 (`1e3a0c3`) — Hardware-Verified `32 KB → 64 KB` Code Cave (`0x0012F000..0x0013EFFF`)**: Audited `TwlBg_n3ds.cxi` boot mapping (`0x00100000..0x0017FFFF` 512 KB bank; SDK `0x0012E160` arena stubs `0x00101096`/`0x001010EC` have zero callers; internal CPU `ExpHeap` `0x0012BE7C` resides in `.bss` `0x0012A63C`; `.rodata` `0x00394000..0x003A3FFF` sits `167 KB` below `0x003CDE88`), bumped `MAX_BYTES` / `STAGE4_MAX_BYTES` to `65,536 B`, and verified on physical New 3DS via a temporary probe in the final page (`0x0013EE00..0x0013EFFC`, `ClkTick = 0x649A7BC1`, `HOME` + `loki.nds` intact).
    * **Stage 3 — Deterministic Reproducer & "Late-VSync Trap" Root Cause (`0x00106480` `nngxWaitVSync`)**:
      * Pressing `START` while on `project-bifrost.nds` **Scene 5/5** (`4,116 B` `BUNDLE` = `2,212` px = `9` rows = `2` Morton bands -> triggers a 2nd `svc 0x52` syscall in VBlank + 15 `TEX_DELTA` `memcmp`s, unlike 1-band Scenes 1–4 `<= 3,384 B`) deterministically reproduced the exact MKDS `RED` framelag even in `G0:CLR-ONLY`: **`57 FPS`, `55% CRC`, looping `19`-frame `LED 3` pattern `Red x2 → Blue → Red x6 → Black → Blue → Black → Blue x7`** (`10/19 = 52.6%` verified packets, `18/19 = 56.8 FPS`).
      * Disassembly of `0x00103D10..0x00103E2E`, `0x00106480`, and `0x001093AC` revealed the mechanism: whenever `DMPGL + bifrost_swap_hook` (`~2.2 ms`) finishes just *after* a nearby 3DS LCD VSync edge, `0x00106480` snapshots the already-incremented `PDC0`/`PDC1` counters (`0x0012CB90`/`94`) and spin-sleeps via `0x001088D0 → 0x001093AC` (`svcSleepThread(0LL)`) for a **full 3DS frame (`+16.71 ms`, waking at `t ≈ 18.9 ms`)** — *after* the next DS VBlank (`16.715 ms`) has already signaled `lgyfb_event`. At `t ≈ 18.9 ms`, `0x00127324` (`bifrost_post_frame_cb`) hit `RED` (`>= 14.5 ms`) and returned in `0 µs`, leaving `ps->rx_staged = 1` stuck; because `g_lgy_wake_tick` (`0x0012A4B8`) is recorded in **software** (`0x00103E70`) when `0x00103E84` returns, subsequent iterations woke late (`18.9 ms`), recorded a late `t_ds_anchor`, dropped incoming packets (`55% CRC`), and stayed trapped in `Red x6` while `12+ ms` of idle CPU time sat unused *inside* `0x00106480`!
    * **`0x00103E18` Pre-VSync Render Slice Architecture (`32,952 / 65,536 B`)**:
      * Installed a 16-byte ARM32 dual-entry vector table at `0x0012F000` (`+0x00 → bifrost_swap_hook`, `+0x04 → bifrost_vsync_hook`) hooked via Thumb `BLX` from `0x00106090` (file `0x003250D0`) and **`0x00103E18`** (file `0x00322E58`, replacing `bl 0x00106480`, which runs **after** `0x001054DC` `LGYFB` VBlank servicing and `0x00103DF2` `svcClearEvent` at `t ≈ 2.2 ms`).
      * `bifrost_vsync_hook(wait_mode)` snapshots `*(0x0012CB90)` & `*(0x0012CB94)` *first* (catching any 3DS VSync that fires while rendering), executes our primary `4.0 ms` cooperative render slice at `t ≈ 2.2 .. 6.2 ms` (`>= 10 ms` before the next DS VBlank regardless of 3DS LCD VSync phase!), and then completes any remaining VSync wait via `0x001088D1` (`svcSleepThread(0LL)`).
      * **Hardware result on physical New 3DS**: **Periodic `RED` framelag is 100% eliminated from BOTH `project-bifrost.nds` Scene 5 + `START` and `loki.nds` (*Mario Kart DS*)!**
    * **Stage 4 — Core-0 `svcSleepThread(0LL)` Micro-Yield Fix for Desert Hills Vertical Scrolling (`32,920 / 65,536 B`, Hardware-Verified)**:
      * Heavy Desert Hills vs. 7 CPUs briefly reintroduced minor vertical scrolling under `4ee4e8d`. An intermediate test restricting Slot B (`0x00127324`), restoring `14.0 / 11.0 ms` cutoffs, and adding a `vblank_late` (`> 6 KB`) skip in `bifrost_swap_hook` failed to stop the scroll while severely slowing initial `64 KB` burst texture loading — proving end-of-frame deadlines were **not** the culprit.
      * Disassembly of `0x001054DC` (at `0x00103DEA`), `0x001083A4`, and `0x001088D0 → 0x001093AC` proved that `0x001054DC` touches zero `LGYFB` hardware registers (only tick-delta math), whereas `0x00106480` (`nngxWaitVSync`) yields Core 0 via **`svcSleepThread(0LL)` (`0x00118868`)**. Holding Core 0 continuously from `t = 0.0 ms` past DS Scanline 0 start (`t = 4.51 ms`) during heavy `4.0–5.5 ms` Desert Hills slices — especially tight `wait_gx_bit_clear(GX_BUSY_P3D)` CPU spins while PICA200 rasterized 4,700 tris in parallel — starved `TwlBg`'s single-core `LGYFB` / `PDC` / `GX` IRQ worker threads.
      * **Fix**: Removed `vblank_late`, kept full Slot A (`4.0 ms`) + Slot B (`2.5 ms`) budgets intact, and added `yield_core0()` (`0x001088D1` → `svcSleepThread(0LL)`) at: `bifrost_vsync_hook` entry (after `PDC0`/`PDC1` snapshot), `wait_gx_bit_clear(GX_BUSY_PSC / GX_BUSY_P3D, 1)` every `256` spins (`GX_BUSY_PPF` in VBlank stays tight/un-yielded), `pipe_should_yield()` (every 32 GX cmds), `step_ingest_staged_packet()` (each `TEX_DELTA` chunk / `DL_DEF` record), after `bifrost_crc16_ccitt()`, `PIPE_STAGE_TEX` (each 8-row band + every 64 batch lookups), and `pica_draw_to_color_rb()` (every 64 batches).
      * **Hardware result on physical New 3DS**: **Zero vertical scrolls / zero `LGYFB` desyncs, zero `RED` framelag, fast burst texture loading, and noticeably higher overall performance than before** on `loki.nds` (Desert Hills vs. 7 CPUs) and `project-bifrost.nds` — ready for Stage D.3 (`bifrost_gxfifo.c` ARM32/VFPv2 hot-path optimization).
  * **Stage D.3a — `bifrost_gxfifo.c` ARM32/VFPv2 Hot-Path Overhaul (Hardware-Verified Playable Milestone)**:
    * **Cache-hot `BifrostGxState` layout (`4,328 / 8,192 B`)**: Relocated `pos_curr`, `cur_x/y/z`, `out_u/v`, `cur_rgba`, `staging[4]`, and the pre-baked lighting cache to offset `0..~508` (pushing the 3.2 KB matrix stacks to the tail) so every hot VFPv2 load uses single-instruction `[r0, #imm]` addressing (eliminating `add ip, r0, #3552` and packing the per-vertex working set into a few contiguous L1 cache lines).
    * **Hot/cold command split & zero-spill `BifrostEmitCtx`**: Split hot opcodes `0x20..0x28` (`COLOR`, `NORMAL`, `TEXCOORD`, `VTX_*`) into `execute_cmd_fast` (`push {lr}` only — down from `push {r4..r7, lr} + vpush {d8-d9} + sub sp, #116`), moved cold matrix/state commands to `noinline` `execute_slow_cmd`, passed output/batch state via a single register-passed `BifrostEmitCtx *`, inlined `emit_tri_fast` directly into `submit_current_vertex` (zero `vpush` and zero 9-register `emit_tri` call per triangle), and latched `ctx->active_batch` (`active_batch->vert_count += 3` on the hot path).
    * **Lazy model-space lighting & specialized matrix/UV ops**: Pre-transforms active lights lazily into model space (`light_md/mh = -(vec_curr * light^T) / 512`) and pre-bakes 255-scaled `baked_dif/spe/amb` + `light_base` in `noinline` `update_light_cache()`, skips specular/shininess when `mat_spe == 0`, exits the light loop early, uses branchless 2-cycle `LSL+ASR` 10-bit sign extension, specializes `MTX_SCALE`/`MTX_TRANS`/`MTX_MULT_4x3`/`MTX_MULT_3x3`, folds UV normalization + mode-1 transform into `TEXCOORD`/`TEXIMAGE_PARAM`/`tex_curr` updates, and packs 32-bit `cur_rgba`.
    * **Verification**: **12/12 host tests PASS** (new `test_stage_d3a_hotpath_parity`), live `melonDS` → `pc_previewer` verified Delfino Square (`3,079 tris`, `54 batches`, `72` textures, `86` DLs, `CRC OK`), `arm11_renderer.bin` = **`34,960 / 65,536 B`** (`30,576 B` spare).
    * **Hardware result on physical New 3DS**: `project-bifrost.nds` Scene 5 locked at **`60 FPS`, `100% CRC`**. On `loki.nds` (*Mario Kart DS*), framerate roughly **doubled** to **~30 FPS on Desert Hills vs. 7 CPUs** (after initial texture load) and **~60 FPS on Baby Park Time Trial** — zero scrolls, zero framelag, genuinely playable!

---

### 8.14. Hardware Safety Incident — Stereoscopic 3D Prototype LCD DC-Bias Image Retention (**DO NOT REPEAT**)

During an experimental `stereo-3d` prototype on physical New 3DS (`TwlBg_n3ds`), enabling raw parallax-barrier MMIO + `PDC0` stereo scanout caused a **severe flickering ghost image of a Mario Kart DS frame on the right side of the Top LCD that persisted even after a full reboot** (temporary LCD DC-bias / inversion image retention, NOT permanent burn-in; it gradually faded after reverting to stock 2D output and displaying a normal bright white 2D screen with 3D OFF).

* **What the deleted `stereo-3d` prototype did wrong (Root Causes)**:
  1. **Re-wrote `LCD_PARALLAX_PWM` (`0x1ED02004 = 0x0A390A39`) and `LCD_PARALLAX_CNT` (`0x1ED02000 = 0x00010001`) on *every single* 60 Hz VBlank** inside `bifrost_swap_hook`, instead of leaving `0x1ED02004` untouched (already initialized once by `TwlBg` at `0x00103F4E`) and writing barrier state only on transitions. Repeatedly resetting an AC liquid-crystal PWM generator every 16.7 ms breaks symmetric +/- charge balance and applies net DC bias across the liquid crystal layer.
  2. **Enabled raw Old-3DS-style `0x1ED02000 = 0x00010001` on New 3DS hardware without CTR `gsp`/`qtm` barrier initialization**: New 3DS uses a multi-zone parallax barrier (normally configured alongside `qtm` / I2C IO-expander and backlight compensation in CTR mode) rather than a naive bare MMIO toggle inside `TWL_FIRM`.
  3. **Drove `PDC0` stereo column-interleaving (`(format & ~0x40) | 0x20`) with a single-buffered, sub-60 Hz / asynchronously updated `right_fb`**: Interleaving a static or sub-60 Hz right-eye buffer against `left_fb` on alternating pixel columns can phase-lock with the Top LCD's 60 Hz AC column-inversion polarity, trapping ions in the LCD alignment layers and producing severe flickering ghosting that survives reboots.
* **Strict DO NOT DO Rules (Mandatory for All Future Sessions & Contributors)**:
  * **DO NOT** write `0x1ED02004` (`LCD_PARALLAX_PWM`) inside any per-frame loop or hook — ever.
  * **DO NOT** write `0x1ED02000` (`LCD_PARALLAX_CNT`) per frame, and **DO NOT** toggle `0x1ED02000 = 0x00010001` blindly on New 3DS without first fully reverse-engineering and verifying Nintendo's official CTR `gsp` + `qtm` New 3DS parallax-barrier and backlight sequence.
  * **DO NOT** set `PDC0_FB_A_FMT` stereo bit `0x20` with a single-buffered or asymmetrically updated right-eye buffer; both eyes must be cleanly double-buffered and swapped in lock-step.
  * **DO NOT** deploy raw LCD/barrier MMIO experiments to physical hardware without verifying every register write against official `gsp` / `TwlBg` disassembly first.
* **Safe Recovery Procedure (If LCD Inversion / DC-Bias Retention Ever Occurs)**:
  1. Immediately stop running the experimental build and restore a known-safe `TwlBg.cxi` (or delete `luma/sysmodules/TwlBg.cxi` to boot stock).
  2. Display a normal bright, neutral 2D screen (e.g., 3DS **System Settings** or HOME menu with **3D slider completely OFF**) for **15–30 minutes** so Nintendo's stock 60 Hz AC LCD driver gently neutralizes the trapped charge (avoid rapid-flashing strobe videos), or leave the console completely powered OFF for a few hours.





