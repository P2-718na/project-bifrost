/*
 * arm11_plugin/src/plugin.s
 *
 * Freestanding ARMv6K plugin uploaded dynamically at runtime from the NDS ROM
 * into TwlBg's pre-allocated RWX RTCom page (0x00201000) via LGY_RTC.
 *
 * ABI with TWPatch RTCom (VAddr 0x0031F328 in TwlBg.cxi):
 *   - Entry 0x00201000 is invoked via `blx r2` (bit 0 = 0 -> 32-bit ARM mode)
 *     with r0 = uint8_t sub_cmd, r1 = uint32_t step_index.
 *   - Offset +0x7C (0x0020107C) MUST store the 32-bit byte size of this binary
 *     for RTCom CMD 0x42 (`ldr r1, [r0, #0x7C]; svc 0x7A`).
 *   - Must preserve r4..r11 (RTCom holds loop counter in r4 and LGY_RTC in r5).
 */

.syntax unified
.arch armv6k
.arm

.section .text.entry, "ax", %progbits
.global _plugin_start
_plugin_start:
    b       rpc_dispatch

/* Pad up to exact offset +0x7C required by RTCom CMD 0x42 icache flush */
.org 0x50
g_patch_site:
    .word   0
g_orig_hw2:
    .word   0
g_orig_target:
    .word   0
g_patch_status:
    .word   0

.org 0x60
g_call_count:
    .word   0
g_hook_frames:
    .word   0
g_hook_enabled:
    .word   0
g_vram_hit_addr:
    .word   0
g_last_probe_mask:
    .word   0

.org 0x7C
g_plugin_byte_size:
    .word   (_plugin_end - _plugin_start)

/* =========================================================================
 * Main RTCom CMD 0x44 RPC Dispatcher (0x00201080)
 * r0 = uint8_t rpc_cmd, r1 = uint32_t step_idx
 * Returns uint8_t response in r0.
 * ========================================================================= */
rpc_dispatch:
    push    {r4-r8, lr}

    /* Increment total RPC invocation counter */
    adr     r4, g_call_count
    ldr     r2, [r4]
    add     r2, r2, #1
    str     r2, [r4]

    and     r0, r0, #0xFF

    cmp     r0, #0x10               /* BIFROST_RPC_PING */
    beq     .L_cmd_ping

    cmp     r0, #0x11               /* BIFROST_RPC_GET_CALL_COUNT */
    beq     .L_cmd_call_count

    cmp     r0, #0x20               /* BIFROST_RPC_PROBE_LGYFB1 */
    beq     .L_cmd_probe_vram

    cmp     r0, #0x21               /* BIFROST_RPC_GET_LAST_FRAME_LO */
    beq     .L_cmd_hook_frames

    cmp     r0, #0x30               /* BIFROST_RPC_ENABLE_DMPGL_HOOK */
    beq     .L_cmd_enable_hook

    cmp     r0, #0x31               /* BIFROST_RPC_DISABLE_DMPGL_HOOK */
    beq     .L_cmd_disable_hook

    /* Unknown sub-command -> return 0xEE */
    mov     r0, #0xEE
    pop     {r4-r8, pc}

.L_cmd_ping:
    mov     r0, #0xB1               /* BIFROST_RPC_ACK_MAGIC */
    pop     {r4-r8, pc}

.L_cmd_call_count:
    and     r0, r2, #0xFF
    pop     {r4-r8, pc}

.L_cmd_hook_frames:
    adr     r4, g_hook_frames
    ldr     r0, [r4]
    and     r0, r0, #0xFF
    pop     {r4-r8, pc}

/* =========================================================================
 * BIFROST_RPC_PROBE_LGYFB1 (0x20)
 * Scans TwlBg's 3DS VRAM region (0x1F300000 .. 0x1F5FF000) for the 8-pixel
 * RGB555 sync bar written to NDS VRAM_A (MODE_FB0 -> LGYFB1 DMA):
 *   P0 = White (R=31, G=31, B=31)
 *   P1 = Red   (R=31, G=0,  B=0)
 *   P2 = Green (R=0,  G=31, B=0)
 * Checks both 16-bit RGB555/RGBA5551 and 32-bit RGBA8 (linear & Morton 8x8).
 * ========================================================================= */
.L_cmd_probe_vram:
    mov     r6, #0                  /* Result mask */
    ldr     r4, =0x1F300000         /* Start of TwlBg VRAM capture window */
    ldr     r5, =0x1F5FF000         /* End of scan window */

    /* First search for 32-bit RGBA8 LGYFB1 output (White = 0xFFFFFFFF or 0xF8F8F8FF) */
.L_scan32_loop:
    ldr     r0, [r4]
    ldr     r2, =0x070707FF         /* Normalize 5-bit->8-bit expansion low bits + alpha */
    orr     r1, r0, r2
    mvn     r2, #0                  /* 0xFFFFFFFF */
    cmp     r1, r2
    bne     .L_scan32_next

    /* Candidate White pixel at [r4]! Check adjacent Morton offsets:
     * Linear / Morton X+1 = +4 bytes; Rotated 90-deg Morton Y+1 = +8 bytes */
    ldr     r2, [r4, #4]            /* Check Red at +4 */
    bl      check_rgba8_red
    cmp     r0, #1
    beq     .L_found_linear_or_mx

    ldr     r2, [r4, #8]            /* Check Red at +8 (90-deg rotated Morton) */
    bl      check_rgba8_red
    cmp     r0, #1
    bne     .L_scan32_next

    /* Confirm Green at +32 (Morton offset 8 * 4 bytes) */
    ldr     r2, [r4, #32]
    bl      check_rgba8_green
    cmp     r0, #1
    bne     .L_scan32_next

    orr     r6, r6, #0x03           /* FOUND_SYNC (0x1) | MORTON_TILED (0x2) */
    b       .L_record_vram_hit

.L_found_linear_or_mx:
    /* Check Green at +8 (linear X=2) or +16 (Morton index 4 = X=2) */
    ldr     r2, [r4, #8]
    bl      check_rgba8_green
    cmp     r0, #1
    beq     .L_hit_linear32

    ldr     r2, [r4, #16]
    bl      check_rgba8_green
    cmp     r0, #1
    bne     .L_scan32_next
    orr     r6, r6, #0x03           /* FOUND_SYNC | MORTON_TILED */
    b       .L_record_vram_hit

.L_hit_linear32:
    orr     r6, r6, #0x01           /* FOUND_SYNC (linear) */
    b       .L_record_vram_hit

.L_scan32_next:
    /* Also check 16-bit RGB555/RGBA5551 raw capture (P0=0x7FFF/0xFFFF, P1=0x001F/0xF801) */
    ldrh    r0, [r4]
    bic     r0, r0, #0x8000
    ldr     r1, =0x7FFF
    cmp     r0, r1
    bne     .L_advance_ptr

    ldrh    r0, [r4, #2]            /* Linear / Morton X=1 (+2 bytes) */
    bic     r0, r0, #0x8000
    cmp     r0, #0x001F
    beq     .L_hit_16bit_mx

    ldrh    r0, [r4, #4]            /* Rotated Morton (+4 bytes) */
    bic     r0, r0, #0x8000
    cmp     r0, #0x001F
    bne     .L_advance_ptr
    orr     r6, r6, #0x0F           /* FOUND_SYNC | MORTON | 15-BIT EXACT */
    b       .L_record_vram_hit

.L_hit_16bit_mx:
    ldrh    r0, [r4, #4]
    bic     r0, r0, #0x8000
    cmp     r0, #0x03E0
    beq     .L_hit_16bit_linear
    ldrh    r0, [r4, #8]            /* Morton X=2 (index 4 -> +8 bytes) */
    bic     r0, r0, #0x8000
    cmp     r0, #0x03E0
    bne     .L_advance_ptr
    orr     r6, r6, #0x0F           /* FOUND_SYNC | MORTON | MAGIC/15-BIT READY */
    b       .L_record_vram_hit

.L_hit_16bit_linear:
    orr     r6, r6, #0x0D           /* FOUND_SYNC | linear 15-bit */
    b       .L_record_vram_hit

.L_advance_ptr:
    /* LGYFB tile origins are always at least 64-byte (8x8 tile) aligned */
    add     r4, r4, #64
    cmp     r4, r5
    blo     .L_scan32_loop
    b       .L_probe_finish

.L_record_vram_hit:
    adr     r0, g_vram_hit_addr
    str     r4, [r0]

.L_probe_finish:
    adr     r0, g_hook_enabled
    ldr     r1, [r0]
    cmp     r1, #0
    orrne   r6, r6, #0x10           /* BIFROST_PROBE_HOOK_ACTIVE */

    adr     r0, g_last_probe_mask
    str     r6, [r0]
    mov     r0, r6
    pop     {r4-r8, pc}

/* Helpers: check RGBA8 / ABGR8 Red and Green high bits */
check_rgba8_red:
    /* Accept either 0xF80000FF (R high) or 0xFF0000F8 (ABGR/RGBA endianness) */
    and     r1, r2, #0xF0000000
    and     r3, r2, #0x00F00000
    and     r7, r2, #0x0000F000
    cmp     r3, #0
    movne   r0, #0
    bxne    lr
    cmp     r7, #0
    movne   r0, #0
    bxne    lr
    cmp     r1, #0xF0000000
    moveq   r0, #1
    movne   r0, #0
    bx      lr

check_rgba8_green:
    /* In RGBA8 (0x00F800FF) or ABGR8 (0xFF00F800), middle green byte is >= 0xF0 */
    and     r3, r2, #0x00F00000
    cmp     r3, #0x00F00000
    moveq   r0, #1
    bxne    lr
    bx      lr

/* =========================================================================
 * BIFROST_RPC_ENABLE_DMPGL_HOOK (0x30) & DISABLE (0x31)
 * Non-persistently patches TwlBg's top-screen DMPGL callsite in RAM via
 * svcBackdoor (0x7C), auto-detecting New 3DS (0x003008B2 -> 0x00305524) vs
 * Old 3DS (0x00300862 -> 0x003054B8) by verifying the original Thumb bytes
 * before touching .text.
 * ========================================================================= */
.L_cmd_enable_hook:
    adr     r0, k_install_patch
    svc     0x7C                    /* svcBackdoor: executes k_install_patch in SVC mode */
    adr     r4, g_patch_status
    ldr     r0, [r4]
    cmp     r0, #0x30
    bne     .L_enable_hook_fail
    adr     r4, g_patch_site
    ldr     r0, [r4]
    bic     r0, r0, #3
    mov     r1, #16
    svc     0x7A                    /* Flush icache on patched callsite */
    adr     r4, g_hook_enabled
    mov     r1, #1
    str     r1, [r4]
    mov     r0, #0x30
    pop     {r4-r8, pc}

.L_enable_hook_fail:
    mov     r0, #0xFE
    pop     {r4-r8, pc}

.L_cmd_disable_hook:
    adr     r0, k_remove_patch
    svc     0x7C
    adr     r4, g_patch_site
    ldr     r0, [r4]
    cmp     r0, #0
    beq     .L_disable_hook_done
    bic     r0, r0, #3
    mov     r1, #16
    svc     0x7A
.L_disable_hook_done:
    adr     r4, g_hook_enabled
    mov     r1, #0
    str     r1, [r4]
    mov     r0, #0x31
    pop     {r4-r8, pc}

/* Runs in ARM11 Kernel/Supervisor mode via svc 0x7C */
k_install_patch:
    cpsid   if
    /* Temporarily grant Domain 0-15 Manager access (DACR = 0xFFFFFFFF) to write .text */
    mrc     p15, 0, r3, c3, c0, 0
    mvn     r2, #0
    mcr     p15, 0, r2, c3, c0, 0

    /* 1. Try New 3DS TwlBg signature at 0x003008B2: blx 0x00305524 (F004 EE38) */
    ldr     r0, =0x003008B2
    ldrh    r1, [r0]
    ldr     r2, =0xF004
    cmp     r1, r2
    bne     .L_try_o3ds
    ldrh    r1, [r0, #2]
    ldr     r2, =0xEE38
    cmp     r1, r2
    bne     .L_try_o3ds
    ldr     ip, =0x00305524
    b       .L_sig_matched

.L_try_o3ds:
    /* 2. Try Old 3DS TwlBg signature at 0x00300862: blx 0x003054B8 (F004 EE2A) */
    ldr     r0, =0x00300862
    ldrh    r1, [r0]
    ldr     r2, =0xF004
    cmp     r1, r2
    bne     .L_sig_mismatch
    ldrh    r1, [r0, #2]
    ldr     r2, =0xEE2A
    cmp     r1, r2
    bne     .L_sig_mismatch
    ldr     ip, =0x003054B8

.L_sig_matched:
    /* Record matched callsite metadata for clean unhook and trampoline call */
    adr     r1, g_patch_site
    str     r0, [r1]
    adr     r1, g_orig_hw2
    str     r2, [r1]
    adr     r1, g_orig_target
    str     ip, [r1]

    /* Compute Thumb-1/ARMv6 `blx dmpgl_frame_hook`:
     * pc_aligned = (patch_site + 4) & ~3
     * diff = dmpgl_frame_hook - pc_aligned
     * High 11 bits: 0xF000 | ((diff >> 12) & 0x7FF)
     * Low  11 bits: 0xE800 | ((diff >> 1)  & 0x7FE) (H=11101 for BLX to ARM!) */
    add     r2, r0, #4
    bic     r2, r2, #3
    adr     r1, dmpgl_frame_hook
    sub     r1, r1, r2

    mov     r2, r1, asr #12
    ldr     ip, =0x07FF
    and     r2, r2, ip
    orr     r2, r2, #0xF000
    strh    r2, [r0]

    mov     r2, r1, asr #1
    bic     r2, r2, #1
    and     r2, r2, ip
    orr     r2, r2, #0xE800
    strh    r2, [r0, #2]

    /* Clean D-cache & invalidate I-cache for patched callsite */
    bic     r0, r0, #31
    mcr     p15, 0, r0, c7, c10, 1  /* Clean D-cache MVA */
    mov     r1, #0
    mcr     p15, 0, r1, c7, c10, 4  /* DSB */
    mcr     p15, 0, r1, c7, c5, 0   /* Invalidate entire I-cache */

    adr     r1, g_patch_status
    mov     r2, #0x30
    str     r2, [r1]
    mcr     p15, 0, r3, c3, c0, 0   /* Restore original DACR */
    bx      lr

.L_sig_mismatch:
    adr     r1, g_patch_status
    mov     r2, #0xFE
    str     r2, [r1]
    mcr     p15, 0, r3, c3, c0, 0   /* Restore original DACR */
    bx      lr

k_remove_patch:
    cpsid   if
    mrc     p15, 0, r3, c3, c0, 0
    mvn     r2, #0
    mcr     p15, 0, r2, c3, c0, 0

    adr     r1, g_patch_site
    ldr     r0, [r1]
    cmp     r0, #0
    beq     .L_remove_done

    ldr     r1, =0xF004
    strh    r1, [r0]
    adr     r2, g_orig_hw2
    ldr     r1, [r2]
    strh    r1, [r0, #2]

    bic     r0, r0, #31
    mcr     p15, 0, r0, c7, c10, 1
    mov     r1, #0
    mcr     p15, 0, r1, c7, c10, 4
    mcr     p15, 0, r1, c7, c5, 0

.L_remove_done:
    adr     r1, g_patch_status
    mov     r2, #0
    str     r2, [r1]
    mcr     p15, 0, r3, c3, c0, 0
    bx      lr

/* =========================================================================
 * Live TwlBg DMPGL Frame Hook (4-byte aligned ARM target)
 * Invoked every 60Hz frame from TwlBg 0x003008B2 (N3DS) or 0x00300862 (O3DS)!
 * ========================================================================= */
.balign 4
dmpgl_frame_hook:
    push    {r4, lr}

    /* 1. Count active 60Hz DMPGL frames executed on ARM11 */
    adr     r4, g_hook_frames
    ldr     r0, [r4]
    add     r0, r0, #1
    str     r0, [r4]

    /* 2. Invoke TwlBg's original DMPGL uProjection + screen pass */
    adr     r4, g_orig_target
    ldr     r3, [r4]
    blx     r3

    pop     {r4, pc}

.balign 4
.ltorg
