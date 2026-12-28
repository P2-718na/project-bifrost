/*
 * docs/twlbg_n3ds_ref.c — Annotated Reference Pseudocode for TwlBg_n3ds.cxi
 *
 * IMPORTANT: This file is DOCUMENTATION ONLY (NOT compiled or linked!).
 * It captures the ~5 TwlBg_n3ds routines that Project Bifrost depends on, so
 * both humans and agents can reason about VSync timing, memory safety, HOME
 * suspend/resume, and SVC behavior without repeatedly disassembling the CXI.
 *
 * Title / Program ID : TwlBg (New 3DS) / 0x00040138000001FF
 * Status legend      : [PROVEN]     = verified in disassembly and/or N3DS hardware
 *                      [HYPOTHESIS] = inferred, not yet proven directly on hardware
 *
 * We still patch dumps/TwlBg_n3ds.cxi via tools/twlbg_tool.py (injecting only
 * a 4-byte boot `bl` stub at 0x00300166 and a 4-byte swap `bl` hook at
 * 0x00106090); our actual renderer (arm11_renderer/src/stage4_renderer.c) is
 * compiled with GCC to a standalone .text-only binary at 0x0012F000.
 */

#include <stdint.h>

/* ============================================================================
 * 1. ExHeader & Hardware Execution Constraints  [PROVEN]
 * ============================================================================
 *
 * From dumps/TwlBg_n3ds.cxi ExHeader (file 0x200..0xA00):
 *   core_ver     = 2
 *   Flag0        = 0x04  -> IdealProcessor = 0, AffinityMask = 0b01 (Core 0 ONLY)
 *   Flag1        = 0x00  -> New 3DS 804 MHz = OFF, L2 cache = OFF
 *   Flag2        = 0x00
 *   priority     = 0x10  (main thread priority)
 *   KernelFlags  = 0x000380 (descriptor 0xFF000380):
 *                    MemoryType = 0, SharedPageWriting = 1,
 *                    PrivilegePriority = 1, AllowMainArgs = 1, Core2 = 0
 *   HandleTable  = 0 (descriptor 0xFE000000 = kernel default)
 *   Privileged   = SVC 0x7A (cacheflush/exec helper), SVC 0x7C (KernelSetState)
 *
 * Hardware clock proof (project-bifrost.nds PEEK32 preset 25 `ClkTick`):
 *   1,000,000 iterations of a ~10-cycle Thumb volatile decrement loop took
 *   0x009B4576 = 10,175,862 ticks @ 268,111,856 Hz (~10.18 ticks/iter)
 *   => [PROVEN] TwlBg_n3ds runs at 268 MHz (1x Old 3DS speed), NOT 804 MHz.
 *
 * Threading & Event limits under TWL_FIRM:
 *   - [PROVEN] svcCreateEvent (0x0011386C, svc 0x17) returns 0xC8601801
 *     (RL_STATUS | RS_OUTOFRESOURCE | RM_OS | RD_LIMIT_REACHED).
 *     TWL_FIRM's Kernel11 sets TwlBg's Event ResourceLimit quota equal to the
 *     exact number of Events TwlBg allocates at boot (zero headroom).
 *   - [PROVEN] Calling svcCreateThread (0x00118844, svc 0x08) at runtime during
 *     live DS execution immediately hard-froze TwlBg before nngxSwapBuffers
 *     could flip — even with proc_id = -2 (Core 0), prio = 0x3E, and a valid
 *     3.75 KB stack at 0x002FE000.
 *   - [PROVEN] ExHeader AffinityMask = 0b01 disallows proc_id = 1 (Core 1).
 *   - [HYPOTHESIS] Runtime svcCreateThread freezes because TWL_FIRM Kernel11
 *     cannot safely allocate kernel/TLS thread structures after FCRAM handoff
 *     to LGY (DS mode).
 *   - [HYPOTHESIS] Optional untested ExHeader edits for N3DS-only headroom:
 *     Flag1 = 0x03 (804 MHz + L2) and Flag0 = 0x0C (AffinityMask = 0b11).
 *     Not used for baseline because Old 3DS has only a single 268 MHz Core 0.
 *
 * Design consequence:
 *   Use COOPERATIVE WALL-CLOCK TIME-SLICING on Core 0 via svcGetSystemTick()
 *   (0x00112030, verified working on hardware), keeping every call to
 *   bifrost_swap_hook comfortably under TwlBg's 20 ms LGYFB deadline.
 */

/* ============================================================================
 * 2. Runtime Memory Map (after boot -> DS execution)  [PROVEN]
 * ============================================================================
 *
 *   0x00100000 .. 0x001281CC : Live inner executable .text (copied from file
 *                              0x0031F040 .. 0x0034720C at boot 0x00300150)
 *     0x00100540             : TWPatch RTCom handler
 *     0x00100620 .. 0x0010071B : Bifrost RTCom + PEEK32 inner cave (252 B,
 *                              zero inner callers; RTCom lit 0x0031F63C = 0x00100621)
 *   0x001281D0 .. 0x0012E160 : Live inner .bss (zeroed at boot 0x0030016A)
 *     0x0012A480             : Main loop ctx (passed to 0x00103E84/0x00103E70/0x00103D10)
 *     0x0012A4B4             : ctx+0x34 -> uint32_t *p_lgyfb_event_handle (Sticky manual-reset
 *                              event, explicitly cleared by svc 0x19 @ 0x00103DF2; safe to poll
 *                              non-consumingly via svcWaitSynchronization1(h, 0LL) @ 0x00110A88)
 *     0x0012A4B8             : ctx+0x38 -> uint64_t g_lgy_wake_tick (exact svcGetSystemTick()
 *                              stored by 0x00111DD6 -> 0x00103E70 -> 0x00112760 at DS VBlank)
 *     0x0012A5FC             : uint32_t g_lgyfb1_active_va (completed Top buffer)
 *     0x0012BDB8             : VRAM Bank A ExpHeap wrapper (EXPH @ 0x0012BDD0,
 *                              ~1,065.5 KB free at boot: 0x1F1F5A10..0x1F300000)
 *     0x0012BE10             : VRAM Bank B ExpHeap wrapper (EXPH @ 0x0012BE28,
 *                              ~853.5 KB free at boot: 0x1F428210..0x1F4FD800)
 *     0x0012BF8C             : GX IRQ-cleared busy bitmask
 *                              (bit 0 = PSC, bit 4 = PPF, bit 5 = P3D)
 *     0x0012CB80             : PDC VSync state (+0x10 = PDC0 cnt, +0x14 = PDC1 cnt; polled by
 *                              0x00106480 nngxWaitVSync between swap_hook and 0x00127324)
 *   0x0012F000 .. 0x0013EFFF : Bifrost Stage 4 renderer cave (64 KB max;
 *                              copied from unused .rodata 0x00394000..0x003A3FFF & flushed
 *                              via svc 0x7A by boot helper 0x00302728; well inside the 512 KB
 *                              0x00100000..0x0017FFFF code bank and 167 KB below 0x003CDE88)
 *
 *   0x00200000 .. 0x002FFFFF : 1 MB CPU-cached AXI WRAM, boot-zeroed at
 *                              0x00300142 and unused by TwlBg_n3ds at runtime:
 *     0x00202000 .. 0x0020203F : RTCom + PEEK32 state
 *     0x00202040 .. 0x00202107 : BifrostStage4Telemetry (incl. SwPeak/SwLast/SpanPk/LateSkp)
 *     0x00202120 .. 0x00203FFF : BifrostPicaTexCache (128 slots)
 *     0x00204000 .. 0x00205FFF : BifrostGxState
 *     0x00206000 .. 0x0020F3FF : BifrostDrawBatch batches[450]
 *     0x0020F400 .. 0x0020FFFF : batch_tex_slot[450]
 *     0x00210000 .. 0x0021FFFF : BFR1_DECODE_TEMP_VA (64 KB)
 *     0x00220000 .. 0x0022FFFF : BFR1_PAYLOAD_SCRATCH_VA (64 KB)
 *     0x00230000 .. 0x002C8FFF : BifrostTexMemory (512 KB tex + 96 KB pltt)
 *     0x002C9000 .. 0x002FAFFF : BifrostDlCache (192 KB pool + 256 slots)
 *     0x002FB000 .. 0x002FEFFF : TEX_BAND_SCRATCH_VA (16 KB, 8-row RGBA8 band scratch)
 *     0x002FF000 .. 0x002FFFFF : BifrostPipeState (cooperative pipeline & ingest cursor)
 *
 *   0x00300000 .. 0x004AAxxx : Outer init binary (.text/.rodata/.data).
 *                              [PROVEN] UNMAPPED once TwlBg enters DS mode!
 *                              Never jump to or read 0x003xxxxx at runtime.
 *
 *   0x1F3A8180               : Fallback LGYFB1 Top-Screen capture VA (Bank B,
 *                              32-bit RGBA8 LE, 8x8 Morton Z-order)
 *   0x1EC10000 / 0x1EC11000  : LGYFB0 (Bottom) / LGYFB1 (Top) MMIO base regs
 */

/* ============================================================================
 * 3. Verified Inner Helpers & SVC Wrappers  [PROVEN]
 * ============================================================================
 * Note ARM vs Thumb calling convention!
 *   - Thumb functions require bit 0 = 1 (+1).
 *   - ARM32 SVC stubs MUST be called with bit 0 = 0 (NO +1)!
 */

/* Thumb wrappers (call with +1 bit) */
#define TWLBG_ORIG_SWAP_FN_THUMB      0x001088C1u /* PDC0/PDC1 swap backend */
#define TWLBG_FLUSH_DCACHE_THUMB      0x001093DDu /* (va, size) -> svc 0x54 @ 0x00111414 */
#define TWLBG_INVALIDATE_DCACHE_THUMB 0x001127F9u /* (va, size) -> svc 0x52 @ 0x0011140C */
#define TWLBG_EXPHEAP_ALLOC_THUMB     0x0011045Du /* (wrap, sz, align, grp, mode, reuse) */
#define TWLBG_GX_MEMFILL_THUMB        0x0010C2FDu /* (b0, e0, f0, c0, b1, e1, f1, c1) */
#define TWLBG_GX_CMDLIST_THUMB        0x0010C339u /* (cmd_va, sz, flush, flags) */
#define TWLBG_GX_DISPTRANS_THUMB      0x0010C391u /* (src, sw, sh, dst, dw, dh, flags) */

/* ARM32 SVC stubs (call WITHOUT +1 bit!) */
#define TWLBG_SVC_CREATE_THREAD_ARM   0x00118844u /* svc 0x08 — FREEZES at runtime! */
#define TWLBG_SVC_SLEEP_THREAD_ARM    0x00118868u /* svc 0x0A (r0=ns_lo, r1=ns_hi) */
#define TWLBG_SVC_GET_TICK_ARM        0x00112030u /* svc 0x28 () -> uint64_t ticks */
#define TWLBG_SVC_CREATE_EVENT_ARM    0x0011386Cu /* svc 0x17 — returns 0xC8601801! */
#define TWLBG_SVC_SIGNAL_EVENT_ARM    0x001182E4u /* svc 0x18 */
#define TWLBG_SVC_WAIT_SYNC1_ARM      0x00110A88u /* svc 0x24 (h, timeout_ns_lo/hi) */
#define TWLBG_SVC_EXIT_THREAD_ARM     0x001199FCu /* svc 0x09 */

/* TwlBg_n3ds internal thread creation note [PROVEN]:
 *   Caller 0x0010FD76 -> launcher 0x00104434 -> priority map 0x00108F38 (+32)
 *   -> svcCreateThread 0x00118844. TwlBg only spawns its own threads at boot
 *   (entry 0x00106731 calls outer 0x00305F88 before 0x00300000 is unmapped),
 *   with proc_id = -2 (Core 0) and mapped priorities 0x21 / 0x36.
 */

/* ============================================================================
 * 4. Routine 1 — Outer Boot Copy & svc 0x7A  (0x00300102 .. 0x0030017A)
 * ============================================================================
 * [PROVEN] Runs once at TwlBg startup while 0x00300000 is still mapped.
 * Bifrost replaces the `blx 0x003053E0` (svc 0x7A) call at 0x00300166 with a
 * call to our 48-byte helper at 0x00302728, which flushes TwlBg's inner code,
 * copies arm11_renderer.bin from .rodata 0x00394000 -> 0x0012F000, and calls
 * svc 0x7A a second time so 0x0012F000 is executable with coherent I/D caches.
 */
static void twlbg_outer_boot_init(void) {
    /* 0x00300142: zero 1 MB AXI WRAM at 0x00200000 .. 0x002FFFFF */
    for (uint32_t i = 0; i < 0x00100000u; i++) {
        ((volatile uint8_t *)0x00200000u)[i] = 0u;
    }

    /* 0x00300150: copy inner executable image 0x0031F040 -> 0x00100000 */
    const uint32_t *src = (const uint32_t *)0x0031F040u;
    uint32_t       *dst = (uint32_t *)0x00100000u;
    for (uint32_t off = 0; off < 0x000281CCu; off += 4u) {
        dst[off >> 2] = src[off >> 2];
    }

    /* 0x00300166: originally svc 0x7A (0x003053E0).
     * Patched by tools/twlbg_tool.py -> bl 0x00302728:
     *   1) svc 0x7A(0x00100000, 0x00030000)
     *   2) copy .rodata 0x00394000 -> 0x0012F000 (aligned_len <= 0x10000)
     *   3) svc 0x7A(0x0012F000, aligned_len)
     */

    /* 0x0030016A: zero inner .bss 0x001281D0 .. 0x0012E160 (size 0x5F90) */
    uint32_t *bss = (uint32_t *)0x001281D0u;
    for (uint32_t off = 0; off < 0x00005F90u; off += 4u) {
        bss[off >> 2] = 0u;
    }
}

/* ============================================================================
 * 5. Routine 2 — Main Frame Loop & 20 ms LGYFB Deadline
 *    (0x00111DC0 -> 0x00103E84 -> 0x00103D10 -> 0x00103F04)
 * ============================================================================
 * [PROVEN] TwlBg runs its entire LGYFB0 (bottom) + LGYFB1 (top) pump and
 * DMPGL upscale on a single thread.
 *
 * CRITICAL TIMING FINDING [PROVEN on project-bifrost.nds PrbA]:
 *   If bifrost_swap_hook stalls synchronously past ~20 ms (e.g. 40 ms during
 *   MKDS course loads or synthetic PrbA), TwlBg misses its 0x01312D00 ns
 *   (20 ms) LGYFB wait window, causing LGYFB0/LGYFB1 to lose vertical scanline
 *   phase (both screens scroll upward in steps) and BFR1 packets to desync.
 */
static int twlbg_wait_lgyfb_ready(void *ctx) { /* 0x00103E84 */
    /* 0x00103E8A: timeout literal 0x01312D00 ns = 20,000,000 ns = 20 ms */
    const uint64_t timeout_ns = 0x01312D00ULL;
    uint32_t event_handle = 0; /* *(uint32_t *)(*(uint32_t *)(ctx + 0x34)) */
    int32_t rc = 0; /* svcWaitSynchronization1(0x00110A88)(event_handle, timeout_ns) */
    (void)ctx;
    (void)event_handle;
    (void)timeout_ns;
    /* Returns 0 on timeout (rc << 22 == 0xFF800000? exact check @ 0x00103EA4), 1 on ready. */
    return rc;
}

static void twlbg_render_and_present_frame(void *ctx) { /* 0x00103D10 */
    /* 1. Checks 0x1ED02204 (PDC0?) and 0x1ED02A04 (PDC1?) bit 24 (active flags).
     * 2. Draws LGYFB0 (Bottom Screen) & LGYFB1 (Top Screen) via DMPGL (0x001060CC).
     *    NOTE: TwlBg re-uploads its own DMPGL vertex shader, uniforms,
     *    attributes, and resets GPUREG_STENCIL_TEST (0x0105) = 0xFF00FF00 and
     *    GPUREG_STENCIL_OP (0x0106) = 0 every frame (0x0011837C, 0x001275A4).
     * 3. Calls 0x00105F78 (nngxSwapBuffers) -> our hook at 0x00106090.
     * 4. Signals frame event (0x00110A90) and completes swap (0x00106480).
     */
    (void)ctx;
}

static void twlbg_service_lgyfb_banks(void *ctx) { /* 0x00103F04 */
    /* Services LGYFB0 (ctx+0x04 -> 0x00105590) and LGYFB1 (ctx+0x08 -> 0x00105570)
     * immediately after frame swap so the next DS frame capture stays in phase. */
    (void)ctx;
}

static void twlbg_main_loop_iteration(void *ctx) { /* 0x00111DC0 */
    /* Calls 0x00103E84 (20 ms LGYFB wait); updates idle/fps counters; handles
     * pending PDC/LGYFB mode changes; dispatches twlbg_render_and_present_frame,
     * twlbg_service_lgyfb_banks, and finally 0x00103EEC (at 0x00111E86) right
     * after nngxSwapBuffers + svcClearEvent (0x00103DF2) + LCD VSync wait (0x00106480):
     *   void (*cb)(void) = *(void (**)(void))0x00127324; // setter: 0x00101638
     *   if (cb) cb();
     * [PROVEN] At boot (0x001001D2), TwlBg calls setter 0x00101638 with non-zero
     * stock no-op stub 0x00101095 (`bx lr`)! Therefore bifrost_swap_hook MUST
     * re-install our callback whenever `*(u32*)0x00127324 != self_cb` (checking
     * `== 0` fails if 0x00127324 is reset to 0x00101095, verified via CbLast=0xE2000000).
     * [PROVEN] LGYFB1 BFR1 packet ingest (`svc 0x52` + Morton header peek/decode)
     * MUST run inside bifrost_swap_hook (0x00106090, BEFORE svcClearEvent 0x00103DF2
     * and LCD VSync wait 0x00106480); reading LGYFB1 inside 0x00127324 returned
     * BIFROST_ERR_NO_SYNC (-3) on 100% of frames.
     * [PROVEN on physical New 3DS, project-bifrost.nds G3 & loki.nds MKDS]:
     *   - Inside bifrost_swap_hook (0x00106090, 4.51 ms DS VBlank): 2.5 ms max
     *     scroll-free (3.0 ms scrolls; unrolled unpack + deferred CRC/ingest
     *     measures SwPeak = 0.57 ms on Scene 5).
     *   - CRITICAL PHASE-DRIFT FINDING [PROVEN]: 0x00106480 blocks on BOTH
     *     3DS LCD VSync counters (PDC0/PDC1 @ 0x0012CB80+16/20, ~59.8324 Hz)
     *     between bifrost_swap_hook and 0x00127324. Because DS LGY (59.8261 Hz)
     *     and 3DS LCD drift through a full 16.715 ms beat every ~2.6 min,
     *     0x00106480 periodically wakes late in the DS frame or AFTER the next
     *     DS VBlank has already fired. Anchoring 0x00127324 work to TwlBg's
     *     DS wakeup tick *(u32*)0x0012A4B8 (14.0 ms soft / 11.0 ms heavy cutoff)
     *     + non-consuming svcWaitSynchronization1(*(u32*)(*(u32*)0x0012A4B4), 0)
     *     eliminated all scrolling and NO_SYNC desyncs across 8+ min of 8-kart
     *     MKDS Desert Hills + attract-mode courses! */
    if (!twlbg_wait_lgyfb_ready(ctx)) {
        /* Proceed on timeout / bookkeeping */
    }
    twlbg_service_lgyfb_banks(ctx);
    twlbg_render_and_present_frame(ctx);
}

/* ============================================================================
 * 6. Routine 3 — Dual Bifrost Hooks: Swap (0x00106090) & Pre-VSync (0x00103E18)
 * ============================================================================
 * 16-byte ARM32 dual-entry vector table at 0x0012F000 (.text.entry):
 *   0x0012F000 : ldr pc, [pc, #0] -> bifrost_swap_hook  (Thumb +1)
 *   0x0012F004 : ldr pc, [pc, #0] -> bifrost_vsync_hook (Thumb +1)
 *
 * Hook 1 — 0x00106090 (file 0x003250D0, inside nngxSwapBuffers 0x00105F78):
 *   stock : bl  0x001088C0  (bytes: 02 f0 16 fc)
 *   patch : blx 0x0012F000  (bytes: 28 f0 b6 ef)
 *   Screen 0 (Top Screen) unpacks LGYFB1 BFR1 + DisplayTransfers color_va -> left_fb.
 *
 * Hook 2 — 0x00103E18 (file 0x00322E58, inside twlbg_render_and_present_frame 0x00103D10,
 *          AFTER 0x001054DC LGYFB VBlank service and 0x00103DF2 svcClearEvent):
 *   stock : bl  0x00106480  (bytes: 02 f0 32 fb)
 *   patch : blx 0x0012F004  (bytes: 2b f0 f4 e8)
 *   [PROVEN] Stock 0x00106480 snapshots PDC0/PDC1 VSync counters (0x0012CB90/94)
 *   and spin-sleeps via 0x001088D0 -> 0x001093AC (svcSleepThread(0LL)).
 *   bifrost_vsync_hook snapshots 0x0012CB90/94 first at t ~= 2.2 ms, executes
 *   our primary 4.0 ms cooperative render slice inside the idle VSync wait
 *   (eliminating the post-VSync Late-VSync Trap / periodic RED framelag), and
 *   then completes any remaining PDC0/PDC1 VSync wait.
 *
 * Stereo note [PROVEN in disassembly — HARDWARE SAFETY WARNING!]:
 *   At 0x00106050, format = (format & ~0x40) | 0x20 enables stereo PDC0 output
 *   (writing PDC0_FB_A_RIGHT_1/2 at 0x1EF00494/498 inside 0x0010B1E4).
 *   [CRITICAL DO NOT DO — PHYSICAL N3DS INCIDENT, see docs/FINDINGS.md §8.14]:
 *   NEVER write 0x1ED02004 (LCD_PARALLAX_PWM) or 0x1ED02000 (LCD_PARALLAX_CNT)
 *   every VBlank, NEVER blindly poke 0x1ED02000 = 0x00010001 on New 3DS without
 *   verified gsp/qtm barrier setup, and NEVER drive PDC0 stereo bit 0x20 with a
 *   single-buffered / sub-60 Hz right_fb — doing so caused severe flickering
 *   LCD DC-bias image retention on physical New 3DS that persisted across a
 *   reboot before fading on a bright white 2D screen (3D OFF).
 */
typedef void (*twlbg_swap_fn_t)(
    uint32_t screen,     /* r0: 0 = Top LCD, 1 = Bottom LCD */
    uint32_t buf_idx,    /* r1 */
    uint32_t left_fb,    /* r2: linear VRAM VA of Top/Bottom back buffer */
    uint32_t right_fb,   /* r3: right-eye FB (when stereo bit 0x20 set) */
    uint32_t stride,     /* sp+0: bytes per column (240*bpp, 480..1024) */
    uint32_t format,     /* sp+4: PDC/DisplayTransfer output format */
    uint32_t active_idx  /* sp+8 */
);

/* ============================================================================
 * 7. Routine 4 — HOME Menu Suspend / Resume (0x00105796 .. 0x0010581A)
 * ============================================================================
 * [PROVEN] On HOME press, TwlBg:
 *   1. Stops LGYFB capture engines: *(volatile uint32_t *)reg |= 1u;
 *      for both LGYFB0 (0x1EC10000) and LGYFB1 (0x1EC11000).
 *   2. Saves/replaces control bit at 0x1EC1100C = 1.
 *   3. Loops waiting for HOME menu applet to release GSP/LCD (0x00104400).
 *   4. Restores 0x1EC1100C and restarts LGYFB0 & LGYFB1:
 *      *(volatile uint32_t *)reg &= ~1u;
 *
 * Why HOME shifts/realigns vertical scroll [PROVEN]:
 *   Stopping and restarting LGYFB0/LGYFB1 resets their capture scanline phase,
 *   which is why repeated HOME presses step the scroll back into alignment on
 *   affected MKDS courses after a >20 ms stall desynced them.
 *
 * Why formal ExpHeap::Alloc (0x0011045D) is mandatory [PROVEN]:
 *   HOME allocates temporary VRAM from TwlBg's Bank A / Bank B ExpHeaps;
 *   reserving our RB/CmdList/VBO/TexPool through ExpHeap::Alloc (leaving
 *   ~149.5 KB free in Bank B) prevents HOME from colliding with our buffers.
 */
static void twlbg_home_suspend_resume(void *ctx) { /* 0x00105796..0x0010581A */
    /* Stops each LGYFB engine in table 0x00121008 (LGYFB0=0x1EC10000, LGYFB1=0x1EC11000): */
    volatile uint32_t **lgy_regs = (volatile uint32_t **)0x00121008u;
    int32_t count = 0; /* *(int32_t *)(ctx + 0x10) */
    (void)ctx;

    for (int32_t i = 0; i < count; i++) {
        *lgy_regs[i] |= 1u;   /* Stop LGYFB capture */
    }
    uint32_t saved_ctrl = *(volatile uint32_t *)0x1EC1100Cu;
    *(volatile uint32_t *)0x1EC1100Cu = 1u;

    /* ... waits in loop (0x001057BE..0x00105804) for HOME resume ... */

    *(volatile uint32_t *)0x1EC1100Cu = saved_ctrl;
    for (int32_t i = 0; i < count; i++) {
        *lgy_regs[i] &= ~1u;  /* Restart LGYFB capture (resets scanline phase) */
    }
}
