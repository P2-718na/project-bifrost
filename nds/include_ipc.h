#ifndef BIFROST_IPC_H
#define BIFROST_IPC_H

#include <stdint.h>

/*
 * Shared ARM9 <-> ARM7 FIFO IPC messages (over FIFO_USER_01) for Project Bifrost
 */

#define BIFROST_IPC_CMD_MASK        0xFF000000u
#define BIFROST_IPC_UPLOAD_PLUGIN   0x01000000u /* ARM9 -> ARM7: Upload & icache-flush ARM11 plugin */
#define BIFROST_IPC_PING_ARM11      0x02000000u /* ARM9 -> ARM7: Send BIFROST_RPC_PING (0x10)       */
#define BIFROST_IPC_PROBE_LGYFB1    0x03000000u /* ARM9 -> ARM7: Send BIFROST_RPC_PROBE_LGYFB1      */
#define BIFROST_IPC_SET_DMPGL_HOOK  0x04000000u /* ARM9 -> ARM7: low byte 1=enable, 0=disable       */

/* ARM7 -> ARM9 status packet packed into 32 bits:
 *   [31:24] = event tag (0x81=upload done, 0x82=ping reply, 0x83=probe reply, 0x84=hook reply)
 *   [23:16] = ok flag (1 = RTC ACK received, 0 = timeout / running in DS emulator)
 *   [15:8]  = aux byte (e.g. ARM11 hook frame count low byte)
 *   [7:0]   = primary return byte from ARM11 plugin
 */
#define BIFROST_IPC_EVT_UPLOAD      0x81u
#define BIFROST_IPC_EVT_PING        0x82u
#define BIFROST_IPC_EVT_PROBE       0x83u
#define BIFROST_IPC_EVT_HOOK        0x84u

#define BIFROST_PACK_IPC_REPLY(evt, ok, aux, val) \
    ((((uint32_t)(evt) & 0xFFu) << 24) | \
     (((uint32_t)(ok)  & 0xFFu) << 16) | \
     (((uint32_t)(aux) & 0xFFu) <<  8) | \
     ((uint32_t)(val)  & 0xFFu))

#endif /* BIFROST_IPC_H */
