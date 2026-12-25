/*
 * arm11_plugin/src/plugin.s
 *
 * Compact, freestanding Thumb-1 ARMv6K plugin (<= 252 bytes) embedded
 * directly inside TwlBg's live, kernel-mapped 0x00100000 inner code segment
 * at the zero-inner-caller cave 0x00100620 .. 0x0010071B (file 0x0031F660).
 *
 * RW data page (0x00202000, verified mapped & zeroed at boot on real N3DS):
 *   +0x00 : g_call_count
 *   +0x0C : g_vram_hit_addr   (3DS VRAM address where RGBA8 Morton sync hit)
 *   +0x14 : g_active_cmd
 *   +0x18 : g_peek_addr
 *   +0x1C : g_peek_val
 *   +0x20 : g_hit_red         (*(u32*)(hit + 4)  — expect 0xFB0000FF)
 *   +0x24 : g_hit_green       (*(u32*)(hit + 16) — expect 0x00FB00FF)
 *   +0x28 : g_hit_p8_raw      (*(u32*)(hit + 0x100))
 *   +0x2C : g_decoded_magic   (expect 0x31524642 = 'BFR1')
 */

.syntax unified
.arch armv6k
.thumb

.equ DATA_BASE,         0x00202000
.equ OFF_CALL_COUNT,    0x00
.equ OFF_VRAM_HIT_ADDR, 0x0C
.equ OFF_ACTIVE_CMD,    0x14
.equ OFF_PEEK_ADDR,     0x18
.equ OFF_PEEK_VAL,      0x1C
.equ OFF_HIT_RED,       0x20
.equ OFF_HIT_GREEN,     0x24
.equ OFF_HIT_P8_RAW,    0x28
.equ OFF_DECODED_MAGIC, 0x2C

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

    ldr     r2, [r4, #OFF_CALL_COUNT]
    adds    r2, r2, #1
    str     r2, [r4, #OFF_CALL_COUNT]
    str     r0, [r4, #OFF_ACTIVE_CMD]

    cmp     r0, #0x10               /* BIFROST_RPC_PING */
    beq     .L_ping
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

.L_err:
    movs    r0, #0xEE
.L_ret:
    pop     {r4-r7, pc}

/* Multi-step PEEK32 (steps 1..4 = LE addr, steps 5..8 = LE val) */
.L_cont:
    ldr     r2, [r4, #OFF_ACTIVE_CMD]
    cmp     r2, #0x40
    bne     .L_err
    subs    r1, r1, #1
    cmp     r1, #7
    bhi     .L_err
    movs    r2, #OFF_PEEK_ADDR
    adds    r2, r2, r1
    cmp     r1, #3
    bhi     .L_peek_rd
    strb    r0, [r4, r2]
    bne     .L_ret
    ldr     r2, [r4, #OFF_PEEK_ADDR]
    lsrs    r3, r2, #12
    lsrs    r1, r4, #12             /* r4 == DATA_BASE (0x00202000); r1 dead, r0 preserved */
    cmp     r3, r1
    bne     .L_err
    movs    r3, #3
    bics    r2, r3                  /* force 4-byte alignment */
    ldr     r2, [r2]                /* guarded read strictly inside 0x00202000..0x00202FFF */
    str     r2, [r4, #OFF_PEEK_VAL]
    pop     {r4-r7, pc}
.L_peek_rd:
    ldrb    r0, [r4, r2]
    pop     {r4-r7, pc}

/* 32-bit RGBA8 8x8 Morton sync-bar probe (+0 White, +4 Red, +16 Green) + BFR1 decode */
.L_probe:
    movs    r6, #0
    ldr     r4, =0x1F300000
    ldr     r5, =0x1F5FF000
    ldr     r7, =0x070707FF
    ldr     r3, =0xF0F0F000
    mvns    r1, r6                  /* r1 = 0xFFFFFFFF */

.L_scan:
    ldr     r0, [r4]                /* White at +0 */
    orrs    r0, r7
    cmp     r0, r1
    bne     .L_next

    movs    r2, #0xF0
    lsls    r2, r2, #24             /* r2 = 0xF0000000 (Red mask) */
    ldr     r0, [r4, #4]            /* Red at Morton X+1 (+4) */
    ands    r0, r3
    cmp     r0, r2
    bne     .L_next

    lsrs    r2, r2, #8              /* r2 = 0x00F00000 (Green mask) */
    ldr     r0, [r4, #16]           /* Green at Morton X+2 (+16) */
    ands    r0, r2
    cmp     r0, r2
    beq     .L_hit

.L_next:
    adds    r4, r4, #64
    cmp     r4, r5
    blo     .L_scan
    movs    r0, #0
    pop     {r4-r7, pc}

.L_hit:
    movs    r6, #0x03               /* FOUND_SYNC | MORTON_TILED */
    ldr     r5, =DATA_BASE
    str     r4, [r5, #OFF_VRAM_HIT_ADDR]
    ldr     r0, [r4, #4]
    str     r0, [r5, #OFF_HIT_RED]
    ldr     r0, [r4, #16]
    str     r0, [r5, #OFF_HIT_GREEN]

    /* Tile 1 (x = 8..15, y = 0) at +0x100: unpack P8, P9, P10 -> 'BFR1' magic */
    adds    r4, r4, #255
    adds    r4, r4, #1
    ldr     r0, [r4, #0]
    str     r0, [r5, #OFF_HIT_P8_RAW]
    bl      rgba8_to_555
    movs    r7, r1                  /* P8 */
    ldr     r0, [r4, #4]
    bl      rgba8_to_555
    lsls    r1, r1, #15
    orrs    r7, r1                  /* P8 | (P9 << 15) */
    ldr     r0, [r4, #16]
    bl      rgba8_to_555
    lsls    r1, r1, #30
    orrs    r7, r1                  /* magic = P8 | (P9 << 15) | (P10 << 30) */
    str     r7, [r5, #OFF_DECODED_MAGIC]

    ldr     r1, =0x31524642         /* 'BFR1' */
    cmp     r7, r1
    bne     .L_done
    movs    r6, #0x07               /* FOUND_SYNC | MORTON_TILED | FOUND_MAGIC */
.L_done:
    movs    r0, r6
    pop     {r4-r7, pc}

.thumb_func
rgba8_to_555:
    lsrs    r1, r0, #27             /* R5 = bits 31:27 */
    lsls    r2, r0, #8
    lsrs    r2, r2, #27             /* G5 = bits 23:19 */
    lsls    r2, r2, #5
    orrs    r1, r2
    lsls    r2, r0, #16
    lsrs    r2, r2, #27             /* B5 = bits 15:11 */
    lsls    r2, r2, #10
    orrs    r1, r2
    bx      lr

.balign 4
.ltorg
