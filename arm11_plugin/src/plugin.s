/*
 * arm11_plugin/src/plugin.s
 *
 * Freestanding, position-independent Thumb-1 ARMv6K plugin embedded directly
 * inside TwlBg.cxi .text at build time (DsFatalError vtable cave, kernel-mapped
 * R-X at boot — zero runtime upload, zero svc 0x7A, zero L1 cache coherency bugs).
 *
 *   - New 3DS TwlBg_n3ds.cxi : 0x00302728 .. 0x003029AC (644 B, RTCom lit | 1)
 *   - Old 3DS TwlBg.cxi      : 0x003026BC .. 0x00302940 (644 B, RTCom lit | 1)
 *
 * ABI with TWPatch RTCom CMD 0x44 (VAddr 0x0031F580 N3DS / 0x0031F328 O3DS):
 *   - r0 = uint8_t param_byte (0..255)
 *   - r1 = uint32_t step_index (0, 1, 2, ... across CONT_NEXT 0x81)
 *   - Returns uint8_t response in r0 (sent back in LGY_RTC +0x12).
 *   - Preserves r4..r11 (AAPCS).
 *
 * RW data page (0x00202000, zeroed by TwlBg boot):
 *   +0x00 : g_call_count      (uint32_t, incremented once per step 0 call)
 *   +0x04 : g_hook_frames     (uint32_t)
 *   +0x08 : g_sig_status      (uint32_t: 0x3A=N3DS, 0x3B=O3DS, 0xFE=bad, 0=off)
 *   +0x0C : g_vram_hit_addr   (uint32_t: 3DS VRAM address of LGYFB1 sync hit)
 *   +0x10 : g_last_probe_mask (uint32_t)
 *   +0x14 : g_active_cmd      (uint32_t: sub-command latched on step 0)
 *   +0x18 : g_peek_addr       (uint32_t: little-endian address for PEEK32)
 *   +0x1C : g_peek_val        (uint32_t: read value returned in steps 5..8)
 */

.syntax unified
.arch armv6k
.thumb

.equ DATA_BASE,         0x00202000
.equ OFF_CALL_COUNT,    0x00
.equ OFF_HOOK_FRAMES,   0x04
.equ OFF_SIG_STATUS,    0x08
.equ OFF_VRAM_HIT_ADDR, 0x0C
.equ OFF_PROBE_MASK,    0x10
.equ OFF_ACTIVE_CMD,    0x14
.equ OFF_PEEK_ADDR,     0x18
.equ OFF_PEEK_VAL,      0x1C

.section .text.entry, "ax", %progbits
.align 2
.global _plugin_start
.thumb_func
_plugin_start:
    push    {r4-r7, lr}
    ldr     r4, =DATA_BASE
    uxtb    r0, r0

    /* Multi-step continuation (r1 > 0): only PEEK32 (0x40) uses steps 1..8 */
    cmp     r1, #0
    bne     .L_cont_step

    /* Step 0: increment call counter and latch active sub-command */
    ldr     r2, [r4, #OFF_CALL_COUNT]
    adds    r2, r2, #1
    str     r2, [r4, #OFF_CALL_COUNT]
    str     r0, [r4, #OFF_ACTIVE_CMD]

    cmp     r0, #0x10               /* BIFROST_RPC_PING */
    beq     .L_cmd_ping
    cmp     r0, #0x11               /* BIFROST_RPC_GET_CALL_COUNT */
    beq     .L_cmd_call_count
    cmp     r0, #0x20               /* BIFROST_RPC_PROBE_LGYFB1 */
    beq     .L_cmd_probe_vram
    cmp     r0, #0x21               /* BIFROST_RPC_GET_LAST_FRAME_LO */
    beq     .L_cmd_hook_frames
    cmp     r0, #0x30               /* BIFROST_RPC_ENABLE_DMPGL_HOOK (RO sig check) */
    beq     .L_cmd_verify_callsite
    cmp     r0, #0x31               /* BIFROST_RPC_DISABLE_DMPGL_HOOK (clear sig) */
    beq     .L_cmd_clear_status
    cmp     r0, #0x40               /* BIFROST_RPC_PEEK32 (start multi-step read) */
    beq     .L_cmd_peek_init

.L_ret_err:
    movs    r0, #0xEE
.L_ret:
    pop     {r4-r7, pc}

.L_cmd_ping:
    movs    r0, #0xB1               /* BIFROST_RPC_ACK_MAGIC */
    pop     {r4-r7, pc}

.L_cmd_call_count:
    uxtb    r0, r2
    pop     {r4-r7, pc}

.L_cmd_hook_frames:
    ldr     r0, [r4, #OFF_HOOK_FRAMES]
    uxtb    r0, r0
    pop     {r4-r7, pc}

.L_cmd_clear_status:
    movs    r1, #0
    str     r1, [r4, #OFF_SIG_STATUS]
    movs    r0, #0x31
    pop     {r4-r7, pc}

/* =========================================================================
 * BIFROST_RPC_PEEK32 (0x40) — Live ARM11 32-bit Hardware Memory Reader
 *   step 0    : r0=0x40       -> resets g_peek_addr, returns 0x40
 *   steps 1..4: r0=addr byte  -> stores LE byte into g_peek_addr;
 *                                on step 4, reads *(uint32_t*)(addr & ~3)
 *                                into g_peek_val; echoes r0
 *   steps 5..8: r0=ignored    -> returns LE byte 0..3 of g_peek_val
 * ========================================================================= */
.L_cmd_peek_init:
    movs    r1, #0
    str     r1, [r4, #OFF_PEEK_ADDR]
    movs    r0, #0x40
    pop     {r4-r7, pc}

.L_cont_step:
    ldr     r2, [r4, #OFF_ACTIVE_CMD]
    cmp     r2, #0x40
    bne     .L_ret_err

    cmp     r1, #4
    bhi     .L_peek_read_byte

    /* Steps 1..4: store addr byte at DATA_BASE + 0x17 + r1 */
    movs    r2, #0x17
    adds    r2, r2, r1
    strb    r0, [r4, r2]
    cmp     r1, #4
    bne     .L_ret

    /* Step 4 complete: perform word-aligned 32-bit read */
    ldr     r2, [r4, #OFF_PEEK_ADDR]
    lsrs    r2, r2, #2
    lsls    r2, r2, #2
    ldr     r2, [r2]
    str     r2, [r4, #OFF_PEEK_VAL]
    pop     {r4-r7, pc}

.L_peek_read_byte:
    cmp     r1, #8
    bhi     .L_ret_err
    /* Steps 5..8: read val byte at DATA_BASE + 0x17 + r1 (0x1C..0x1F) */
    movs    r2, #0x17
    adds    r2, r2, r1
    ldrb    r0, [r4, r2]
    pop     {r4-r7, pc}

/* =========================================================================
 * BIFROST_RPC_ENABLE_DMPGL_HOOK (0x30) — Read-only TwlBg callsite check
 * ========================================================================= */
.L_cmd_verify_callsite:
    ldr     r0, =0x003008B2         /* N3DS blx 0x00305524: F004 EE38 */
    ldrh    r1, [r0]
    ldr     r2, =0xF004
    cmp     r1, r2
    bne     .L_try_o3ds
    ldrh    r1, [r0, #2]
    ldr     r2, =0xEE38
    cmp     r1, r2
    bne     .L_try_o3ds
    movs    r0, #0x3A
    b       .L_store_sig

.L_try_o3ds:
    ldr     r0, =0x00300862         /* O3DS blx 0x003054B8: F004 EE2A */
    ldrh    r1, [r0]
    ldr     r2, =0xF004
    cmp     r1, r2
    bne     .L_sig_bad
    ldrh    r1, [r0, #2]
    ldr     r2, =0xEE2A
    cmp     r1, r2
    bne     .L_sig_bad
    movs    r0, #0x3B
    b       .L_store_sig

.L_sig_bad:
    movs    r0, #0xFE
.L_store_sig:
    str     r0, [r4, #OFF_SIG_STATUS]
    pop     {r4-r7, pc}

/* =========================================================================
 * BIFROST_RPC_PROBE_LGYFB1 (0x20)
 * Scans TwlBg's 3DS VRAM window (0x1F300000..0x1F5FF000, 64B tile stride)
 * for the RGB555 sync bar (White, Red, Green) in RGBA8 or 15-bit RGB555.
 * ========================================================================= */
.L_cmd_probe_vram:
    movs    r6, #0                  /* Result bitmask */
    ldr     r4, =0x1F300000
    ldr     r5, =0x1F5FF000

.L_scan_loop:
    /* 1. Check 32-bit RGBA8 White (0xFFFFFFFF or 0xF8F8F8FF) */
    ldr     r0, [r4]
    ldr     r2, =0x070707FF
    orrs    r0, r2
    mvns    r2, r6                  /* If r6==0, r2=0xFFFFFFFF; wait: only reach here when r6==0 */
    cmp     r0, r2
    bne     .L_scan_16bit

    ldr     r2, [r4, #4]
    bl      check_rgba8_red
    cmp     r0, #1
    beq     .L_found_mx32

    ldr     r2, [r4, #8]            /* Rotated 90-deg Morton Red at +8 */
    bl      check_rgba8_red
    cmp     r0, #1
    bne     .L_scan_16bit

    ldr     r2, [r4, #32]           /* Rotated Morton Green at +32 */
    bl      check_rgba8_green
    cmp     r0, #1
    bne     .L_scan_16bit
    movs    r6, #0x03               /* FOUND_SYNC | MORTON_TILED */
    b       .L_record_hit

.L_found_mx32:
    ldr     r2, [r4, #8]
    bl      check_rgba8_green
    cmp     r0, #1
    beq     .L_hit_lin32

    ldr     r2, [r4, #16]
    bl      check_rgba8_green
    cmp     r0, #1
    bne     .L_scan_16bit
    movs    r6, #0x03               /* FOUND_SYNC | MORTON_TILED */
    b       .L_record_hit

.L_hit_lin32:
    movs    r6, #0x01               /* FOUND_SYNC (linear) */
    b       .L_record_hit

.L_scan_16bit:
    /* 2. Check 16-bit RGB555/RGBA5551 (White=0x7FFF, Red=0x001F, Green=0x03E0) */
    ldr     r7, =0x7FFF
    ldrh    r0, [r4]
    ands    r0, r7
    cmp     r0, r7
    bne     .L_next_tile

    ldrh    r0, [r4, #2]
    ands    r0, r7
    cmp     r0, #0x1F
    beq     .L_hit_16_mx

    ldrh    r0, [r4, #4]
    ands    r0, r7
    cmp     r0, #0x1F
    bne     .L_next_tile
    movs    r6, #0x0F               /* FOUND_SYNC | MORTON | 15-bit */
    b       .L_record_hit

.L_hit_16_mx:
    ldr     r1, =0x03E0
    ldrh    r0, [r4, #4]
    ands    r0, r7
    cmp     r0, r1
    beq     .L_hit_16_lin
    ldrh    r0, [r4, #8]
    ands    r0, r7
    cmp     r0, r1
    bne     .L_next_tile
    movs    r6, #0x0F
    b       .L_record_hit

.L_hit_16_lin:
    movs    r6, #0x0D
    b       .L_record_hit

.L_next_tile:
    adds    r4, r4, #64
    cmp     r4, r5
    blo     .L_scan_loop
    b       .L_probe_done

.L_record_hit:
    ldr     r0, =DATA_BASE
    str     r4, [r0, #OFF_VRAM_HIT_ADDR]

.L_probe_done:
    ldr     r0, =DATA_BASE
    ldr     r1, [r0, #OFF_SIG_STATUS]
    cmp     r1, #0
    beq     .L_probe_store
    movs    r1, #0x10               /* BIFROST_PROBE_HOOK_ACTIVE (sig verified) */
    orrs    r6, r1
.L_probe_store:
    str     r6, [r0, #OFF_PROBE_MASK]
    movs    r0, r6
    pop     {r4-r7, pc}

/* Helpers (Thumb-1, preserve r4-r7) */
.thumb_func
check_rgba8_red:
    ldr     r1, =0xF0F0F000
    movs    r3, #0xF0
    lsls    r3, r3, #24             /* 0xF0000000 */
    ands    r2, r1
    movs    r0, #0
    cmp     r2, r3
    bne     1f
    movs    r0, #1
1:  bx      lr

.thumb_func
check_rgba8_green:
    movs    r3, #0xF0
    lsls    r3, r3, #16             /* 0x00F00000 */
    ands    r2, r3
    movs    r0, #0
    cmp     r2, r3
    bne     2f
    movs    r0, #1
2:  bx      lr

.balign 4
.ltorg
