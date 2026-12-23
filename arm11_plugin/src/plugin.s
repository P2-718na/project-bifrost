/*
 * arm11_plugin/src/plugin.s
 *
 * Compact, freestanding Thumb-1 ARMv6K plugin (<= 252 bytes) embedded
 * directly inside TwlBg's live, kernel-mapped 0x00100000 inner code segment
 * at the zero-inner-caller cave 0x00100620 .. 0x0010071B (file 0x0031F660).
 *
 * ABI with TWPatch RTCom CMD 0x44 (VAddr 0x00100540, lit [0x0031F63C]=0x00100621):
 *   - r0 = uint8_t param_byte (0..255)
 *   - r1 = uint32_t step_index (0, 1, 2, ... across CONT_NEXT 0x81)
 *   - Returns uint8_t response in r0 (sent back in LGY_RTC +0x12).
 *   - Preserves r4..r11 (AAPCS).
 *
 * RW data page (0x00202000, verified mapped & zeroed at boot on real N3DS):
 *   +0x00 : g_call_count
 *   +0x08 : g_sig_status
 *   +0x0C : g_vram_hit_addr   (exact 3DS VRAM address where LGYFB1 sync bar landed)
 *   +0x10 : g_last_probe_mask
 *   +0x14 : g_active_cmd
 *   +0x18 : g_peek_addr
 *   +0x1C : g_peek_val
 */

.syntax unified
.arch armv6k
.thumb

.equ DATA_BASE,         0x00202000
.equ OFF_CALL_COUNT,    0x00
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
    cmp     r1, #0
    bne     .L_cont

    /* Step 0: increment call count and latch active sub-command */
    ldr     r2, [r4, #OFF_CALL_COUNT]
    adds    r2, r2, #1
    str     r2, [r4, #OFF_CALL_COUNT]
    str     r0, [r4, #OFF_ACTIVE_CMD]

    cmp     r0, #0x10               /* BIFROST_RPC_PING */
    beq     .L_ping
    cmp     r0, #0x11               /* BIFROST_RPC_GET_CALL_COUNT */
    beq     .L_cnt
    cmp     r0, #0x20               /* BIFROST_RPC_PROBE_LGYFB1 */
    beq     .L_probe
    cmp     r0, #0x40               /* BIFROST_RPC_PEEK32 */
    bne     .L_err
    movs    r1, #0
    str     r1, [r4, #OFF_PEEK_ADDR]
    pop     {r4-r7, pc}             /* r0 is already 0x40 */

.L_ping:
    movs    r0, #0xB1               /* BIFROST_RPC_ACK_MAGIC */
    pop     {r4-r7, pc}

.L_cnt:
    uxtb    r0, r2
    pop     {r4-r7, pc}

.L_err:
    movs    r0, #0xEE
.L_ret:
    pop     {r4-r7, pc}

/* Multi-step PEEK32 (steps 1..4 = LE addr, steps 5..8 = LE val) */
.L_cont:
    ldr     r2, [r4, #OFF_ACTIVE_CMD]
    cmp     r2, #0x40
    bne     .L_err
    subs    r1, r1, #1              /* 0..3 addr, 4..7 val */
    cmp     r1, #7
    bhi     .L_err
    movs    r2, #OFF_PEEK_ADDR
    adds    r2, r2, r1
    cmp     r1, #3
    bhi     .L_peek_rd
    strb    r0, [r4, r2]
    bne     .L_ret                  /* echo r0 for steps 1..3 */
    ldr     r2, [r4, #OFF_PEEK_ADDR]
    lsrs    r2, r2, #2
    lsls    r2, r2, #2
    ldr     r2, [r2]
    str     r2, [r4, #OFF_PEEK_VAL]
    pop     {r4-r7, pc}
.L_peek_rd:
    ldrb    r0, [r4, r2]
    pop     {r4-r7, pc}

/* Compact LGYFB1 sync-bar probe across 0x1F300000..0x1F5FF000 (64B stride) */
.L_probe:
    movs    r6, #0                  /* mask = 0; also used for ~0 */
    ldr     r4, =0x1F300000
    ldr     r5, =0x1F5FF000
    ldr     r7, =0x070707FF
    mvns    r1, r6                  /* 0xFFFFFFFF */

.L_scan:
    /* 1. 32-bit RGBA8 White (0xFFFFFFFF / 0xF8F8F8FF) + Red at +4 or +8 */
    ldr     r0, [r4]
    orrs    r0, r7
    cmp     r0, r1
    bne     .L_try16

    ldr     r3, =0xF0F0F000
    movs    r1, #0xF0
    lsls    r1, r1, #24             /* 0xF0000000 */
    ldr     r2, [r4, #4]
    ands    r2, r3
    cmp     r2, r1
    bne     .L_chk32_morton
    movs    r6, #0x01               /* FOUND_SYNC (linear RGBA8) */
    b       .L_hit
.L_chk32_morton:
    ldr     r2, [r4, #8]
    ands    r2, r3
    cmp     r2, r1
    bne     .L_restore_ff
    movs    r6, #0x03               /* FOUND_SYNC | MORTON (RGBA8) */
    b       .L_hit
.L_restore_ff:
    mvns    r1, r6                  /* restore r1 = 0xFFFFFFFF (r6 is 0) */

.L_try16:
    /* 2. 16-bit RGB555/RGBA5551 White (0x7FFF) + Red (0x001F) at +2 or +4 */
    ldr     r3, =0x7FFF
    ldrh    r0, [r4]
    ands    r0, r3
    cmp     r0, r3
    bne     .L_next
    ldrh    r0, [r4, #2]
    ands    r0, r3
    cmp     r0, #0x1F
    bne     .L_chk16_morton
    movs    r6, #0x0D               /* FOUND_SYNC | 15-bit linear */
    b       .L_hit
.L_chk16_morton:
    ldrh    r0, [r4, #4]
    ands    r0, r3
    cmp     r0, #0x1F
    bne     .L_next
    movs    r6, #0x0F               /* FOUND_SYNC | MORTON | 15-bit */
    b       .L_hit

.L_next:
    adds    r4, r4, #64
    cmp     r4, r5
    blo     .L_scan
    b       .L_done

.L_hit:
    ldr     r0, =DATA_BASE
    str     r4, [r0, #OFF_VRAM_HIT_ADDR]
.L_done:
    ldr     r0, =DATA_BASE
    str     r6, [r0, #OFF_PROBE_MASK]
    movs    r0, r6
    pop     {r4-r7, pc}

.balign 4
.ltorg
