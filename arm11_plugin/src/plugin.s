/*
 * arm11_plugin/src/plugin.s
 *
 * Freestanding ARMv6K plugin uploaded dynamically at runtime from the NDS ROM
 * into TwlBg's code page (0x00201000) via TWPatch RTCom (LGY_RTC 0x1EC47100).
 *
 * ABI with TWPatch RTCom (VAddr 0x0031F328 O3DS / 0x0031F580 N3DS):
 *   - CMD 0x41 writes bytes starting at 0x00200FFC (4-byte pre-pad + plugin).
 *   - CMD 0x42 executes `svc 0x7A(0x00201000, *(u32*)0x0020107C)`
 *     (AddCodeSegment, page-aligned 0x00001000 bytes).
 *   - CMD 0x44 invokes 0x00201000 via `blx r2` (bit 0 = 0 -> 32-bit ARM mode)
 *     with r0 = uint8_t sub_cmd, r1 = uint32_t step_index.
 *   - Must preserve r4..r11 (RTCom holds loop counter in r4 and LGY_RTC in r5).
 *
 * Memory layout (strict W^X separation):
 *   - 0x00201000 .. 0x00201FFF : RX code page (NEVER written after CMD 0x42!)
 *   - 0x00202000 .. 0x00202FFF : RW data page (zeroed by TwlBg boot at 0x300142)
 *       +0x00 : g_call_count
 *       +0x04 : g_hook_frames
 *       +0x08 : g_sig_status (0x3A=N3DS, 0x3B=O3DS, 0xFE=mismatch, 0=cleared)
 *       +0x0C : g_vram_hit_addr
 *       +0x10 : g_last_probe_mask
 */

.syntax unified
.arch armv6k
.arm

.equ DATA_BASE,         0x00202000
.equ OFF_CALL_COUNT,    0x00
.equ OFF_HOOK_FRAMES,   0x04
.equ OFF_SIG_STATUS,    0x08
.equ OFF_VRAM_HIT_ADDR, 0x0C
.equ OFF_PROBE_MASK,    0x10

.section .text.entry, "ax", %progbits
.global _plugin_start
_plugin_start:
    b       rpc_dispatch

/* Pad up to exact offset +0x7C required by RTCom CMD 0x42 (svc 0x7A size).
 * Must be 4KB page-aligned for AddCodeSegment(0x00201000, 0x00001000). */
.org 0x7C
g_plugin_code_page_size:
    .word   0x00001000

/* =========================================================================
 * Main RTCom CMD 0x44 RPC Dispatcher (0x00201080)
 * r0 = uint8_t rpc_cmd, r1 = uint32_t step_idx
 * Returns uint8_t response in r0.
 * ========================================================================= */
rpc_dispatch:
    push    {r4-r8, lr}

    /* Increment total RPC invocation counter in dedicated RW page (0x00202000) */
    ldr     r4, =DATA_BASE
    ldr     r2, [r4, #OFF_CALL_COUNT]
    add     r2, r2, #1
    str     r2, [r4, #OFF_CALL_COUNT]

    and     r0, r0, #0xFF

    cmp     r0, #0x10               /* BIFROST_RPC_PING */
    beq     .L_cmd_ping

    cmp     r0, #0x11               /* BIFROST_RPC_GET_CALL_COUNT */
    beq     .L_cmd_call_count

    cmp     r0, #0x20               /* BIFROST_RPC_PROBE_LGYFB1 */
    beq     .L_cmd_probe_vram

    cmp     r0, #0x21               /* BIFROST_RPC_GET_LAST_FRAME_LO */
    beq     .L_cmd_hook_frames

    cmp     r0, #0x30               /* BIFROST_RPC_ENABLE_DMPGL_HOOK (RO sig verify) */
    beq     .L_cmd_verify_callsite

    cmp     r0, #0x31               /* BIFROST_RPC_DISABLE_DMPGL_HOOK (clear status) */
    beq     .L_cmd_clear_status

    /* Unknown sub-command -> return 0xEE */
    mov     r0, #0xEE
    pop     {r4-r8, lr}
    bx      lr

.L_cmd_ping:
    mov     r0, #0xB1               /* BIFROST_RPC_ACK_MAGIC */
    pop     {r4-r8, lr}
    bx      lr

.L_cmd_call_count:
    and     r0, r2, #0xFF
    pop     {r4-r8, lr}
    bx      lr

.L_cmd_hook_frames:
    ldr     r0, [r4, #OFF_HOOK_FRAMES]
    and     r0, r0, #0xFF
    pop     {r4-r8, lr}
    bx      lr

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
    ldr     r0, =DATA_BASE
    str     r4, [r0, #OFF_VRAM_HIT_ADDR]

.L_probe_finish:
    ldr     r0, =DATA_BASE
    ldr     r1, [r0, #OFF_SIG_STATUS]
    cmp     r1, #0
    orrne   r6, r6, #0x10           /* BIFROST_PROBE_HOOK_ACTIVE (sig verified) */

    str     r6, [r0, #OFF_PROBE_MASK]
    mov     r0, r6
    pop     {r4-r8, lr}
    bx      lr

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
    movne   r0, #0
    bx      lr

/* =========================================================================
 * BIFROST_RPC_ENABLE_DMPGL_HOOK (0x30) & DISABLE (0x31)
 * SAFE read-only callsite signature check (svc 0x7C is KernelSetState in
 * TwlBg, NOT svcBackdoor 0x7B, so runtime .text patching is intentionally
 * removed here).
 *   0x30: Returns 0x3A (N3DS 0x003008B2 matched: F004 EE38),
 *                 0x3B (O3DS 0x00300862 matched: F004 EE2A),
 *                 0xFE (signature mismatch).
 *   0x31: Clears OFF_SIG_STATUS to 0 and returns 0x31.
 * ========================================================================= */
.L_cmd_verify_callsite:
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
    mov     r0, #0x3A
    b       .L_store_sig_status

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
    mov     r0, #0x3B
    b       .L_store_sig_status

.L_sig_mismatch:
    mov     r0, #0xFE

.L_store_sig_status:
    str     r0, [r4, #OFF_SIG_STATUS]
    pop     {r4-r8, lr}
    bx      lr

.L_cmd_clear_status:
    mov     r1, #0
    str     r1, [r4, #OFF_SIG_STATUS]
    mov     r0, #0x31
    pop     {r4-r8, lr}
    bx      lr

.balign 4
.ltorg
