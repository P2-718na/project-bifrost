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
#define BIFROST_IPC_PEEK32          0x00050000u /* ARM9 -> ARM7: low byte = preset target index 0..4  */

/* Preset ARM11 PEEK32 targets (low byte of BIFROST_IPC_PEEK32, all 4B aligned) */
#define BIFROST_PEEK_RTCOM_ENTRY    0u /* 0x00100540 (RTCom entry — expect 4646B4FF) */
#define BIFROST_PEEK_AXI_WRAM       1u /* 0x00202000 (AXI WRAM RW data page)         */
#define BIFROST_PEEK_N3DS_CALLSITE  2u /* 0x003008B0 (N3DS TwlBg .text)              */
#define BIFROST_PEEK_DSFATAL_CAVE   3u /* 0x00302728 (DsFatalError .text cave)       */
#define BIFROST_PEEK_INNER_BASE     4u /* 0x00100000 (inner code base)               */
#define BIFROST_PEEK_PRESET_COUNT   5u

/* ARM7 -> ARM9 reply packet packed into 24 bits (fits in PXI imm26):
 *   [23:20] = 4-bit event tag (1=upload/connect, 2=ping, 3=probe, 4=hook,
 *                              5=step, 6=peek_lo, 7=peek_hi)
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

#define BIFROST_PACK_IPC_REPLY(evt, ok, aux, val) \
    ((((uint32_t)(evt) & 0x0Fu) << 20) | \
     (((uint32_t)(ok)  & 0x01u) << 16) | \
     (((uint32_t)(aux) & 0xFFu) <<  8) | \
     ((uint32_t)(val)  & 0xFFu))

#endif /* BIFROST_IPC_H */
