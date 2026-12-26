#ifndef BIFROST_IPC_H
#define BIFROST_IPC_H

#include <stdint.h>

/*
 * Shared ARM9 <-> ARM7 IPC messages over calico PxiChannel_User0.
 * calico PXI immediate packets carry 26 payload bits (bits [25:0]).
 */

#define BIFROST_IPC_CMD_MASK        0x00FF0000u
#define BIFROST_IPC_UPLOAD_PLUGIN   0x00010000u /* ARM9 -> ARM7: Connect & ping embedded ARM11 plugin */
#define BIFROST_IPC_PING_ARM11      0x00020000u /* ARM9 -> ARM7: Send BIFROST_RPC_PING (0x10)         */
#define BIFROST_IPC_PROBE_LGYFB1    0x00030000u /* ARM9 -> ARM7: Send BIFROST_RPC_PROBE_LGYFB1        */
#define BIFROST_IPC_SET_DMPGL_HOOK  0x00040000u /* ARM9 -> ARM7: low byte 1=verify, 0=clear           */
#define BIFROST_IPC_PEEK32          0x00050000u /* ARM9 -> ARM7: low byte = preset target index 0..15 */
#define BIFROST_IPC_TELEM_POLL      0x00060000u /* ARM9 -> ARM7: background telemetry poll 0..15      */

/* Preset ARM11 PEEK32 targets (low byte of BIFROST_IPC_PEEK32 / TELEM_POLL, all 4B aligned) */
#define BIFROST_PEEK_VRAM_HIT_ADDR  0u  /* 0x0020200C (g_vram_hit_addr)               */
#define BIFROST_PEEK_DECODED_MAGIC  1u  /* 0x0020202C (g_decoded_magic = 'BFR1')      */
#define BIFROST_PEEK_HIT_RED        2u  /* 0x00202020 (*(u32*)(hit + 4))              */
#define BIFROST_PEEK_HIT_GREEN      3u  /* 0x00202024 (*(u32*)(hit + 16))             */
#define BIFROST_PEEK_HIT_P8_RAW     4u  /* 0x00202028 (*(u32*)(hit + 0x100))          */
#define BIFROST_PEEK_SWAP_FRAMES    5u  /* 0x00202040 (Stage 4 swap_frames)           */
#define BIFROST_PEEK_TOP_FB         6u  /* 0x00202044 (Stage 4 top_fb_va)             */
#define BIFROST_PEEK_TOP_STRIDE     7u  /* 0x00202048 (Stage 4 top_stride)            */
#define BIFROST_PEEK_TOP_FORMAT     8u  /* 0x0020204C (Stage 4 top_format)            */
#define BIFROST_PEEK_BFR1_STATUS    9u  /* 0x00202050 (Stage 4 bfr1_status)           */
#define BIFROST_PEEK_BFR1_FRAME     10u /* 0x00202054 (Stage 4 bfr1_frame_id)         */
#define BIFROST_PEEK_CRC_OK_CNT     11u /* 0x0020205C (Stage 4 bfr1_crc_ok_cnt)       */
#define BIFROST_PEEK_TRI_COUNT      12u /* 0x00202070 (Stage 4 tri_count)             */
#define BIFROST_PEEK_PSC_SPINS      13u /* 0x00202078 (Stage 4c psc_spins)            */
#define BIFROST_PEEK_P3D_SPINS      14u /* 0x0020207C (Stage 4c p3d_spins)            */
#define BIFROST_PEEK_PPF_SPINS      15u /* 0x00202080 (Stage 4c ppf_spins)            */
#define BIFROST_PEEK_FREE_A_VA      16u /* 0x00202098 (TwlBg ExpHeap A free VA)       */
#define BIFROST_PEEK_FREE_A_SZ      17u /* 0x0020209C (TwlBg ExpHeap A free size)     */
#define BIFROST_PEEK_FREE_B_VA      18u /* 0x002020A0 (TwlBg ExpHeap B free VA)       */
#define BIFROST_PEEK_FREE_B_SZ      19u /* 0x002020A4 (TwlBg ExpHeap B free size)     */
#define BIFROST_PEEK_STAGE_MARK     20u /* 0x002020A8 (Stage 4c stage_marker)         */
#define BIFROST_PEEK_PROBE_CORE1_RC 21u /* 0x002020E4 (peak post-frame cb ticks)      */
#define BIFROST_PEEK_PROBE_WRK_RC   22u /* 0x002020E8 (cumulative slice yields)       */
#define BIFROST_PEEK_PROBE_WRK_CORE 23u /* 0x002020EC (last post-frame cb ticks)      */
#define BIFROST_PEEK_PROBE_WRK_RUNS 24u /* 0x002020F0 (completed rendered frames)     */
#define BIFROST_PEEK_PROBE_CLK_TICK 25u /* 0x002020F4 (1M-iter loop tick count)       */
#define BIFROST_PEEK_SWAP_PEAK_TICK 26u /* 0x002020F8 (peak bifrost_swap_hook ticks)  */
#define BIFROST_PEEK_SWAP_LAST_TICK 27u /* 0x002020FC (last bifrost_swap_hook ticks)  */
#define BIFROST_PEEK_SPAN_PEAK_TICK 28u /* 0x00202100 (peak DS-VBlank-to-cb-end span) */
#define BIFROST_PEEK_LATE_VSYNC_SKP 29u /* 0x00202104 (late 3DS VSync skips)          */
#define BIFROST_PEEK_PRESET_COUNT   30u

/* ARM7 -> ARM9 reply packet packed into 24 bits (fits in PXI imm26):
 *   [23:20] = 4-bit event tag (1=upload/connect, 2=ping, 3=probe, 4=hook,
 *                              5=step, 6=peek_lo, 7=peek_hi,
 *                              8=telem_lo, 9=telem_hi)
 *   [16]    = ok flag (1 = RTC ACK received / entering step, 0 = timeout / failed)
 *   [15:8]  = aux byte (count, frame_lo, (mode_bit|step), or high byte of 16-bit half)
 *   [7:0]   = primary return byte (or low byte of 16-bit half)
 */
#define BIFROST_IPC_EVT_UPLOAD      1u
#define BIFROST_IPC_EVT_PING        2u
#define BIFROST_IPC_EVT_PROBE       3u
#define BIFROST_IPC_EVT_HOOK        4u
#define BIFROST_IPC_EVT_STEP        5u
#define BIFROST_IPC_EVT_PEEK_LO     6u
#define BIFROST_IPC_EVT_PEEK_HI     7u
#define BIFROST_IPC_EVT_TELEM_LO    8u
#define BIFROST_IPC_EVT_TELEM_HI    9u

#define BIFROST_PACK_IPC_REPLY(evt, ok, aux, val) \
    ((((uint32_t)(evt) & 0x0Fu) << 20) | \
     (((uint32_t)(ok)  & 0x01u) << 16) | \
     (((uint32_t)(aux) & 0xFFu) <<  8) | \
     ((uint32_t)(val)  & 0xFFu))

#endif /* BIFROST_IPC_H */
