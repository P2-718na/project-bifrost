/*
 * nds_capture/src/entry.S
 *
 * Fixed ARM9 entry vector table at 0x02400000, followed by the patcher-filled
 * BifrostCapConfig block at 0x02400040.
 *
 * Vector offsets (each 4 bytes):
 *   +0x00  bifrost_cap_init()
 *   +0x04  bifrost_hook_g3d_send_dl(src, sz)
 *   +0x08  bifrost_hook_g3d_buffer_op_n(op, args, num)
 *   +0x0C  bifrost_hook_mi_cpu_send32(src, dst, sz)
 *   +0x10  bifrost_hook_gx_load_tex(src, dst_slot_addr, sz)
 *   +0x14  bifrost_hook_gx_load_tex_pltt(src, dst_slot_addr, sz)
 *   +0x18  bifrost_hook_gx_end_load_tex()
 *   +0x1C  bifrost_hook_port_write(reg_addr, val)
 *   +0x20  bifrost_hook_g3_mtx_helper(mtx, cmd, word_cnt)
 *   +0x24  bifrost_cap_on_swap_buffers(swap_flags)
 */

    .arm
    .syntax unified

    .section .text.entry, "ax", %progbits
    .global _bifrost_vectors
_bifrost_vectors:
    b   bifrost_cap_init               /* +0x00 */
    b   bifrost_hook_g3d_send_dl       /* +0x04 */
    b   bifrost_hook_g3d_buffer_op_n   /* +0x08 */
    b   bifrost_hook_mi_cpu_send32     /* +0x0C */
    b   bifrost_hook_gx_load_tex       /* +0x10 */
    b   bifrost_hook_gx_load_tex_pltt  /* +0x14 */
    b   bifrost_hook_gx_end_load_tex   /* +0x18 */
    b   bifrost_hook_port_write        /* +0x1C */
    b   bifrost_hook_g3_mtx_helper     /* +0x20 */
    b   bifrost_cap_on_swap_buffers    /* +0x24 */
    nop                                /* +0x28 */
    nop                                /* +0x2C */
    nop                                /* +0x30 */
    nop                                /* +0x34 */
    nop                                /* +0x38 */
    nop                                /* +0x3C */

    .section .rodata.config, "a", %progbits
    .global bifrost_cap_config
bifrost_cap_config:
    .word 0x00000000  /* +0x00 orig_g3d_send_dl       */
    .word 0x00000000  /* +0x04 orig_g3d_buffer_op_n   */
    .word 0x00000000  /* +0x08 orig_mi_cpu_send32     */
    .word 0x00000000  /* +0x0C orig_gx_load_tex       */
    .word 0x00000000  /* +0x10 orig_gx_load_tex_pltt  */
    .word 0x00000000  /* +0x14 orig_gx_end_load_tex   */
    .word 0x00000001  /* +0x18 flags (bit0 = 15:9)    */
    .word 0x43524642  /* +0x1C magic 'BFRC'           */
    .word 0, 0, 0, 0, 0, 0, 0, 0
