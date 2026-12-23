#ifndef BIFROST_IPC_H
#define BIFROST_IPC_H

#include <stdint.h>

/*
 * Shared ARM9 <-> ARM7 IPC messages over calico PxiChannel_User0.
 * calico PXI immediate packets carry 26 payload bits (bits [25:0]).
 */

#define BIFROST_IPC_CMD_MASK        0x00FF0000u
#define BIFROST_IPC_UPLOAD_PLUGIN   0x00010000u /* ARM9 -> ARM7: Upload & icache-flush ARM11 plugin */
#define BIFROST_IPC_PING_ARM11      0x00020000u /* ARM9 -> ARM7: Send BIFROST_RPC_PING (0x10)       */
#define BIFROST_IPC_PROBE_LGYFB1    0x00030000u /* ARM9 -> ARM7: Send BIFROST_RPC_PROBE_LGYFB1      */
#define BIFROST_IPC_SET_DMPGL_HOOK  0x00040000u /* ARM9 -> ARM7: low byte 1=enable, 0=disable       */

/* ARM7 -> ARM9 reply packet packed into 24 bits (fits in PXI imm26):
 *   [23:20] = 4-bit event tag (1=upload, 2=ping, 3=probe, 4=hook, 5=step)
 *   [16]    = ok flag (1 = RTC ACK received / entering step, 0 = timeout / failed)
 *   [15:8]  = aux byte (e.g. ARM11 call count, hook frame count, or (mode_bit | step_num))
 *   [7:0]   = primary return byte from ARM11 plugin / byte observed
 */
#define BIFROST_IPC_EVT_UPLOAD      1u
#define BIFROST_IPC_EVT_PING        2u
#define BIFROST_IPC_EVT_PROBE       3u
#define BIFROST_IPC_EVT_HOOK        4u
#define BIFROST_IPC_EVT_STEP        5u

#define BIFROST_PACK_IPC_REPLY(evt, ok, aux, val) \
    ((((uint32_t)(evt) & 0x0Fu) << 20) | \
     (((uint32_t)(ok)  & 0x01u) << 16) | \
     (((uint32_t)(aux) & 0xFFu) <<  8) | \
     ((uint32_t)(val)  & 0xFFu))

#endif /* BIFROST_IPC_H */
