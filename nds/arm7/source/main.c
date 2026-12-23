/*
 * nds/arm7/source/main.c
 *
 * Dual-purpose NDS ARM7 firmware for Project Bifrost (calico / libnds v2):
 *  1) Runs standard calico system servers (keypad, VBlank, RTC, PM, block, touch).
 *  2) Drives the RTCom bridge via calico's RTC API (RtcReg_ClockAdj / RtcReg_User)
 *     to upload our ARM11 plugin to TwlBg (0x00201000) and execute RPC commands.
 */

#include <calico.h>
#include <nds.h>
#include <stdint.h>
#include <stdbool.h>
#include "bifrost_protocol.h"
#include "bifrost_arm11_blob.h"
#include "../../include_ipc.h"

/*
 * Performs one RTCom request/ack step with ARM11 TwlBg:
 *   - Old 3DS TwlBg.cxi     : RTCom @ 0x0031F328
 *   - New 3DS TwlBg_n3ds.cxi: RTCom @ 0x0031F580
 *
 * Register mapping (matches LGY_RTC +0x12 and +0x13):
 *   - RtcReg_ClockAdj (0x6) = LGY_RTC +0x12 (RTCom data/param & return byte)
 *   - RtcReg_User     (0x7) = LGY_RTC +0x13 (RTCom control/ack byte)
 *
 * Bounded polling ensures PC DS emulators (which lack ARM11) time out cleanly.
 */
static uint8_t bit_reverse8(uint8_t v) {
    uint8_t r = 0;
    for (int b = 0; b < 8; b++) {
        if (v & (1u << b)) {
            r |= (uint8_t)(1u << (7 - b));
        }
    }
    return r;
}

static bool rtcom_exchange_step(uint8_t ctrl_byte, uint8_t param_byte, uint8_t *out_reply, int max_polls) {
    /* 3dbrew notes LGY_RTC CLKADJ (+0x12) is bit-reversed relative to FREE (+0x13) */
    rtcWriteRegister8(RtcReg_ClockAdj, bit_reverse8(param_byte));
    rtcWriteRegister8(RtcReg_User, ctrl_byte);

    for (int i = 0; i < max_polls; i++) {
        uint8_t st = rtcReadRegister8(RtcReg_User);
        if (st == BIFROST_RTCOM_STAT_READY || st == BIFROST_RTCOM_STAT_DONE) {
            if (out_reply) {
                *out_reply = bit_reverse8(rtcReadRegister8(RtcReg_ClockAdj));
            }
            return true;
        }
        swiDelay(400);
    }

    /* Clear control register cleanly on timeout (e.g. emulator without ARM11) */
    rtcWriteRegister8(RtcReg_User, 0x00u);
    return false;
}

static void rtcom_end_transaction(void) {
    uint8_t dummy = 0;
    rtcom_exchange_step(BIFROST_RTCOM_CONT_END, 0x00u, &dummy, 256);
    rtcWriteRegister8(RtcReg_User, 0x00u);
}

static bool rtcom_exec_rpc1(uint8_t sub_cmd, uint8_t *out_val) {
    bool ok = rtcom_exchange_step(BIFROST_RTCOM_CMD_EXEC, sub_cmd, out_val, 3000);
    if (ok) {
        rtcom_end_transaction();
    }
    return ok;
}

static bool rtcom_upload_arm11_plugin(void) {
    /*
     * RTCom CMD 0x41 writes step 0..3 to 0x00200FFC..0x00200FFF,
     * and step 4 onwards directly to 0x00201000!
     */
    static const uint8_t pre_pad[4] = { 'B', 'F', 'R', '1' };
    uint8_t dummy = 0;

    if (!rtcom_exchange_step(BIFROST_RTCOM_CMD_UPLOAD, pre_pad[0], &dummy, 4000)) {
        return false;
    }
    for (int i = 1; i < 4; i++) {
        if (!rtcom_exchange_step(BIFROST_RTCOM_CONT_NEXT, pre_pad[i], &dummy, 2000)) {
            return false;
        }
    }
    for (size_t i = 0; i < sizeof(g_bifrost_arm11_plugin); i++) {
        if (!rtcom_exchange_step(BIFROST_RTCOM_CONT_NEXT, g_bifrost_arm11_plugin[i], &dummy, 2000)) {
            return false;
        }
    }
    rtcom_end_transaction();

    /* Trigger CMD 0x42: ARM11 svc 0x7A icache flush using size at 0x0020107C */
    if (!rtcom_exchange_step(BIFROST_RTCOM_CMD_FLUSH_ICACHE, 0x00u, &dummy, 3000)) {
        return false;
    }
    rtcom_end_transaction();
    return true;
}

static volatile uint32_t s_pending_cmd = 0;
static volatile bool     s_has_cmd     = false;

static void arm7_pxi_cb(void *user, u32 data) {
    (void)user;
    s_pending_cmd = data;
    s_has_cmd = true;
}

int main(void) {
    /* Read settings from NVRAM */
    envReadNvramSettings();

    /* Set up extended keypad server (X/Y/hinge) */
    keypadStartExtServer();

    /* Configure and enable VBlank interrupt */
    lcdSetIrqMask(DISPSTAT_IE_ALL, DISPSTAT_IE_VBLANK);
    irqEnable(IRQ_VBLANK);

    /* Set up RTC */
    rtcInit();
    rtcSyncTime();

    /* Initialize power management */
    pmInit();

    /* Set up block device peripherals */
    blkInit();

    /* Set up touch screen driver */
    touchInit();
    touchStartServer(80, MAIN_THREAD_PRIO);

    /* Register Project Bifrost ARM9 <-> ARM7 PXI handler */
    pxiSetHandler(PxiChannel_User0, arm7_pxi_cb, NULL);

    while (pmMainLoop()) {
        if (s_has_cmd) {
            uint32_t cmd = s_pending_cmd;
            s_has_cmd = false;

            uint32_t op = cmd & BIFROST_IPC_CMD_MASK;
            if (op == BIFROST_IPC_UPLOAD_PLUGIN) {
                bool ok = rtcom_upload_arm11_plugin();
                uint8_t ping_val = 0;
                if (ok) {
                    ok = rtcom_exec_rpc1(BIFROST_RPC_PING, &ping_val);
                }
                pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_UPLOAD, ok ? 1 : 0, 0, ping_val));
            } else if (op == BIFROST_IPC_PING_ARM11) {
                uint8_t ping_val = 0, cnt_val = 0;
                bool ok = rtcom_exec_rpc1(BIFROST_RPC_PING, &ping_val);
                if (ok) {
                    rtcom_exec_rpc1(BIFROST_RPC_GET_CALL_COUNT, &cnt_val);
                }
                pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_PING, ok ? 1 : 0, cnt_val, ping_val));
            } else if (op == BIFROST_IPC_PROBE_LGYFB1) {
                uint8_t mask = 0, hfrm = 0;
                bool ok = rtcom_exec_rpc1(BIFROST_RPC_PROBE_LGYFB1, &mask);
                if (ok) {
                    rtcom_exec_rpc1(BIFROST_RPC_GET_LAST_FRAME_LO, &hfrm);
                }
                pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_PROBE, ok ? 1 : 0, hfrm, mask));
            } else if (op == BIFROST_IPC_SET_DMPGL_HOOK) {
                uint8_t enable = (uint8_t)(cmd & 1u);
                uint8_t rpc = enable ? BIFROST_RPC_ENABLE_DMPGL_HOOK : BIFROST_RPC_DISABLE_DMPGL_HOOK;
                uint8_t rep = 0;
                bool ok = rtcom_exec_rpc1(rpc, &rep);
                pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_HOOK, ok ? 1 : 0, enable, rep));
            }
        }
        threadWaitForVBlank();
    }

    return 0;
}
