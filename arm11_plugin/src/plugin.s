/*
 * arm11_plugin/src/plugin.s
 *
 * Compact, freestanding Thumb-1 ARMv6K plugin (<= 252 bytes) embedded
 * directly inside TwlBg's live, kernel-mapped 0x00100000 inner code segment
 * at the zero-inner-caller cave 0x00100620 .. 0x0010071B (file 0x0031F660).
 *
 * RW data page (0x00202000, verified mapped & zeroed at boot on real N3DS):
 *   +0x00 : g_call_count
 *   +0x0C : g_vram_hit_addr   (3DS VRAM address where 3-color sync bar hit)
 *   +0x10 : g_last_probe_mask
 *   +0x14 : g_active_cmd
 *   +0x18 : g_peek_addr
 *   +0x1C : g_peek_val
 *   +0x20 : g_hit_word0       (*(u32*)(g_vram_hit_addr + 0))
 *   +0x24 : g_hit_word1       (*(u32*)(g_vram_hit_addr + 4))
 *   +0x28 : g_hit_word2       (*(u32*)(g_vram_hit_addr + 8))
 */

.syntax unified
.arch armv6k
.thumb

.equ DATA_BASE,         0x00202000
.equ OFF_CALL_COUNT,    0x00
.equ OFF_VRAM_HIT_ADDR, 0x0C
.equ OFF_PROBE_MASK,    0x10
.equ OFF_ACTIVE_CMD,    0x14
.equ OFF_PEEK_ADDR,     0x18
.equ OFF_PEEK_VAL,      0x1C
.equ OFF_HIT_W0,        0x20
.equ OFF_HIT_W1,        0x24
.equ OFF_HIT_W2,        0x28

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
    ldr     r2, [r2]                /* ARM7 sends 4-byte aligned addr (& ~3u) */
    str     r2, [r4, #OFF_PEEK_VAL]
    pop     {r4-r7, pc}
.L_peek_rd:
    ldrb    r0, [r4, r2]
    pop     {r4-r7, pc}

/* 3-color (White + Red + Green) LGYFB1 sync-bar probe across 0x1F300000..0x1F5FF000 */
.L_probe:
    movs    r6, #0                  /* mask = 0; mvns r1, r6 -> 0xFFFFFFFF */
    ldr     r4, =0x1F300000
    ldr     r5, =0x1F5FF000
    ldr     r7, =0x070707FF

.L_scan:
    mvns    r1, r6                  /* r1 = 0xFFFFFFFF (r6 is always 0 here) */
    ldr     r0, [r4]
    orrs    r0, r7
    cmp     r0, r1
    bne     .L_try16

    /* 1. 32-bit RGBA8 White + Red + Green */
    ldr     r3, =0xF0F0F000
    movs    r1, #0xF0
    lsls    r1, r1, #24             /* r1 = 0xF0000000 (Red) */
    lsrs    r2, r1, #8              /* r2 = 0x00F00000 (Green) */

    ldr     r0, [r4, #4]            /* linear X+1 Red? */
    ands    r0, r3
    cmp     r0, r1
    bne     .L_chk32_rot
    ldr     r0, [r4, #8]            /* linear X+2 Green? */
    ands    r0, r2
    cmp     r0, r2
    bne     .L_try16
    movs    r6, #0x01               /* FOUND_SYNC (linear RGBA8) */
    b       .L_hit

.L_chk32_rot:
    ldr     r0, [r4, #8]            /* rotated Morton Red at +8? */
    ands    r0, r3
    cmp     r0, r1
    bne     .L_try16
    ldr     r0, [r4, #32]           /* rotated Morton Green at +32? */
    ands    r0, r2
    cmp     r0, r2
    bne     .L_try16
    movs    r6, #0x03               /* FOUND_SYNC | MORTON */
    b       .L_hit

.L_try16:
    /* 2. 16-bit RGB555/RGBA5551 White(0x7FFF) + Red(0x001F) + Green(0x03E0) */
    ldr     r3, =0x7FFF
    movs    r2, #0x1F               /* Red */
    lsls    r1, r2, #5              /* Green = 0x03E0 */

    ldrh    r0, [r4]
    ands    r0, r3
    cmp     r0, r3
    bne     .L_next

    ldrh    r0, [r4, #2]            /* linear X+1 Red? */
    ands    r0, r3
    cmp     r0, r2
    bne     .L_chk16_rot
    ldrh    r0, [r4, #4]            /* linear X+2 Green? */
    ands    r0, r3
    cmp     r0, r1
    bne     .L_next
    movs    r6, #0x0D               /* FOUND_SYNC | 15-bit linear */
    b       .L_hit

.L_chk16_rot:
    ldrh    r0, [r4, #4]            /* Morton Red at +4? */
    ands    r0, r3
    cmp     r0, r2
    bne     .L_next
    ldrh    r0, [r4, #8]            /* Morton Green at +8? */
    ands    r0, r3
    cmp     r0, r1
    bne     .L_next
    movs    r6, #0x0F               /* FOUND_SYNC | MORTON | 15-bit */
    /* fall through to .L_hit */

.L_hit:
    ldr     r0, =DATA_BASE
    str     r4, [r0, #OFF_VRAM_HIT_ADDR]
    ldr     r1, [r4, #0]
    str     r1, [r0, #OFF_HIT_W0]
    ldr     r1, [r4, #4]
    str     r1, [r0, #OFF_HIT_W1]
    ldr     r1, [r4, #8]
    str     r1, [r0, #OFF_HIT_W2]
    movs    r0, r6
    pop     {r4-r7, pc}

.L_next:
    adds    r4, r4, #64
    cmp     r4, r5
    blo     .L_scan
    movs    r0, #0
    pop     {r4-r7, pc}

.balign 4
.ltorg
