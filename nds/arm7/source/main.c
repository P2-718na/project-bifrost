/*
 * nds/arm7/source/main.c
 *
 * Dual-purpose NDS ARM7 firmware for Project Bifrost (calico / libnds v2):
 *  1) Runs standard calico system servers (keypad, VBlank, RTC, PM, block, touch).
 *  2) Drives the TWPatch RTCom bridge via calico's RTC API
 *     (RtcReg_ClockAdj / RtcReg_User) to upload our ARM11 plugin to TwlBg
 *     (0x00201000, RW data at 0x00202000) and execute RPC commands.
 *
 * Polarity note:
 *   calico shifts RTC bytes LSB-first while 3DS LGY_RTC (+0x12 ClockAdj and
 *   +0x13 User) are both bitswapped, so we default to symmetric bit_reverse8
 *   and verify via safe keepalive (CMD 0x83 -> 0x82), falling back to raw if
 *   needed. Transactions are ended cleanly with CMD 0xFE (NOT 0x83).
 */

#include <calico.h>
#include <nds.h>
#include <stdint.h>
#include <stdbool.h>
#include "bifrost_protocol.h"
#include "bifrost_arm11_blob.h"
#include "../../include_ipc.h"

/*
 * RTCom endpoints in TwlBg:
 *   - Old 3DS TwlBg.cxi     : RTCom @ 0x0031F328
 *   - New 3DS TwlBg_n3ds.cxi: RTCom @ 0x0031F580
 *
 * Register mapping (matches LGY_RTC +0x12 and +0x13):
 *   - RtcReg_ClockAdj (0x6) = LGY_RTC +0x12 (RTCom data/param & return byte)
 *   - RtcReg_User     (0x7) = LGY_RTC +0x13 (RTCom control/ack byte)
 */
static bool    s_rtc_bitrev    = true;
static uint8_t s_last_rtc_user = 0x00u;

static uint8_t bit_reverse8(uint8_t v) {
    uint8_t r = 0;
    for (int b = 0; b < 8; b++) {
        if (v & (1u << b)) {
            r |= (uint8_t)(1u << (7 - b));
        }
    }
    return r;
}

static inline void rtc_wr(RtcRegister reg, uint8_t val) {
    rtcWriteRegister8(reg, s_rtc_bitrev ? bit_reverse8(val) : val);
}

static inline uint8_t rtc_rd(RtcRegister reg) {
    uint8_t raw = rtcReadRegister8(reg);
    return s_rtc_bitrev ? bit_reverse8(raw) : raw;
}

static bool rtcom_exchange_step(uint8_t ctrl_byte, uint8_t param_byte, uint8_t *out_reply, int max_polls) {
    rtc_wr(RtcReg_ClockAdj, param_byte);
    rtc_wr(RtcReg_User, ctrl_byte);

    for (int i = 0; i < max_polls; i++) {
        uint8_t st = rtc_rd(RtcReg_User);
        s_last_rtc_user = st;
        if (st == BIFROST_RTCOM_STAT_READY || st == BIFROST_RTCOM_STAT_DONE) {
            if (out_reply) {
                *out_reply = rtc_rd(RtcReg_ClockAdj);
            }
            return true;
        }
        swiDelay(400);
    }

    /* Clear control register cleanly on timeout (e.g. emulator without ARM11) */
    rtc_wr(RtcReg_User, 0x00u);
    return false;
}

static void rtcom_end_transaction(void) {
    /* CMD 0xFE tells TwlBg RTCom (0x31F640) to clear LGY_RTC +0x13 to 0x00 and exit */
    rtc_wr(RtcReg_User, BIFROST_RTCOM_CMD_END);
    for (int i = 0; i < 200; i++) {
        uint8_t st = rtc_rd(RtcReg_User);
        s_last_rtc_user = st;
        if (st == 0x00u) {
            break;
        }
        swiDelay(200);
    }
    if (s_last_rtc_user != 0x00u) {
        rtc_wr(RtcReg_User, 0x00u);
    }
    threadWaitForVBlank();
}

static bool rtcom_exec_rpc1(uint8_t sub_cmd, uint8_t *out_val) {
    bool ok = rtcom_exchange_step(BIFROST_RTCOM_CMD_EXEC, sub_cmd, out_val, 3000);
    if (ok) {
        rtcom_end_transaction();
    }
    return ok;
}

static void emit_step(uint8_t mode_bit, uint8_t step_num, uint8_t ok, uint8_t info) {
    pxiSend(
        PxiChannel_User0,
        BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_STEP, ok, mode_bit | step_num, info)
    );
    /* Give ARM9 several frames to redraw the Bottom Screen before running step */
    for (int f = 0; f < 3; f++) {
        threadWaitForVBlank();
    }
}

/*
 * Uploads g_bifrost_arm11_plugin[] to TwlBg 0x00201000, maps it executable via
 * CMD 0x42 (svc 0x7A AddCodeSegment(0x00201000, 0x1000)), and verifies live
 * execution with BIFROST_RPC_PING (0x10 -> 0xB1).
 *
 * `*out_aux` packs:
 *   bit 7     = detected polarity mode (1 = symmetric bit_reverse8, 0 = raw)
 *   bits 6..0 = step reached:
 *                 1 = Keepalive (CMD 0x83 -> 0x82)
 *                 2 = Upload body (CMD 0x41 + 0x81...)
 *                 3 = AddCodeSegment / RWX (CMD 0x42 -> svc 0x7A)
 *                 4 = Exec Ping (CMD 0x44, 0x10 -> 0xB1)
 */
static bool rtcom_upload_arm11_plugin(uint8_t *out_aux, uint8_t *out_val) {
    /*
     * RTCom CMD 0x41 writes step 0..3 to 0x00200FFC..0x00200FFF,
     * and step 4 onwards directly to 0x00201000.
     * Pre-pad stores little-endian 0x00001000 (matching +0x7C code page size).
     */
    static const uint8_t pre_pad[4] = { 0x00u, 0x10u, 0x00u, 0x00u };
    uint8_t dummy = 0;

    /* Step 1: Safe Keepalive (CMD 0x83 -> expects 0x82, touches NO memory/exec) */
    s_rtc_bitrev = true;
    emit_step(0x80u, 1u, 1u, 0x00u);

    bool ka_ok = rtcom_exchange_step(BIFROST_RTCOM_CMD_KEEPALIVE, 0x00u, &dummy, 600);
    if (ka_ok) {
        rtcom_end_transaction();
    } else {
        /* Retry with raw polarity in case mapping is not bitswapped */
        s_rtc_bitrev = false;
        emit_step(0x00u, 1u, 1u, s_last_rtc_user);
        ka_ok = rtcom_exchange_step(BIFROST_RTCOM_CMD_KEEPALIVE, 0x00u, &dummy, 600);
        if (ka_ok) {
            rtcom_end_transaction();
        }
    }

    uint8_t mode_bit = s_rtc_bitrev ? 0x80u : 0x00u;

    if (!ka_ok) {
        *out_aux = mode_bit | 1u;
        *out_val = s_last_rtc_user;
        return false;
    }

    /* Step 2: Upload 4-byte pre-pad + plugin bytes via CMD 0x41 / CONT_NEXT 0x81 */
    emit_step(mode_bit, 2u, 1u, BIFROST_RTCOM_STAT_DONE);

    uint8_t up_reply = 0;
    if (!rtcom_exchange_step(BIFROST_RTCOM_CMD_UPLOAD, pre_pad[0], &up_reply, 2000)) {
        rtcom_end_transaction();
        *out_aux = mode_bit | 2u;
        *out_val = s_last_rtc_user;
        return false;
    }
    for (int i = 1; i < 4; i++) {
        if (!rtcom_exchange_step(BIFROST_RTCOM_CONT_NEXT, pre_pad[i], &dummy, 2000)) {
            rtcom_end_transaction();
            *out_aux = mode_bit | 2u;
            *out_val = s_last_rtc_user;
            return false;
        }
    }
    for (size_t i = 0; i < sizeof(g_bifrost_arm11_plugin); i++) {
        if (!rtcom_exchange_step(BIFROST_RTCOM_CONT_NEXT, g_bifrost_arm11_plugin[i], &dummy, 2000)) {
            rtcom_end_transaction();
            *out_aux = mode_bit | 2u;
            *out_val = s_last_rtc_user;
            return false;
        }
    }
    rtcom_end_transaction();

    /* Step 3: Trigger CMD 0x42 (ARM11 L1 D-cache eviction sweep, param_byte must be 0x00) */
    emit_step(mode_bit, 3u, 1u, up_reply);

    uint8_t rwx_reply = 0;
    if (!rtcom_exchange_step(BIFROST_RTCOM_CMD_FLUSH_ICACHE, 0x00u, &rwx_reply, 3000)) {
        rtcom_end_transaction();
        *out_aux = mode_bit | 3u;
        *out_val = s_last_rtc_user;
        return false;
    }
    rtcom_end_transaction();

    /* Step 4: Verify live ARM11 execution with BIFROST_RPC_PING (0x10 -> 0xB1) */
    emit_step(mode_bit, 4u, 1u, rwx_reply);

    uint8_t ping_val = 0;
    if (!rtcom_exec_rpc1(BIFROST_RPC_PING, &ping_val)) {
        *out_aux = mode_bit | 4u;
        *out_val = s_last_rtc_user;
        return false;
    }

    *out_aux = mode_bit | 4u;
    *out_val = ping_val;
    return (ping_val == BIFROST_RPC_ACK_MAGIC);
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
                uint8_t aux = 0, val = 0;
                bool ok = rtcom_upload_arm11_plugin(&aux, &val);
                pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_UPLOAD, ok ? 1 : 0, aux, val));
            } else if (op == BIFROST_IPC_PING_ARM11) {
                uint8_t ping_val = 0, cnt_val = 0;
                bool ok = rtcom_exec_rpc1(BIFROST_RPC_PING, &ping_val);
                if (ok) {
                    rtcom_exec_rpc1(BIFROST_RPC_GET_CALL_COUNT, &cnt_val);
                }
                pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_PING, ok ? 1 : 0, cnt_val, ok ? ping_val : s_last_rtc_user));
            } else if (op == BIFROST_IPC_PROBE_LGYFB1) {
                uint8_t mask = 0, hfrm = 0;
                bool ok = rtcom_exec_rpc1(BIFROST_RPC_PROBE_LGYFB1, &mask);
                if (ok) {
                    rtcom_exec_rpc1(BIFROST_RPC_GET_LAST_FRAME_LO, &hfrm);
                }
                pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_PROBE, ok ? 1 : 0, hfrm, ok ? mask : s_last_rtc_user));
            } else if (op == BIFROST_IPC_SET_DMPGL_HOOK) {
                uint8_t enable = (uint8_t)(cmd & 1u);
                uint8_t rpc = enable ? BIFROST_RPC_ENABLE_DMPGL_HOOK : BIFROST_RPC_DISABLE_DMPGL_HOOK;
                uint8_t rep = 0;
                bool ok = rtcom_exec_rpc1(rpc, &rep);
                pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_HOOK, ok ? 1 : 0, enable, ok ? rep : s_last_rtc_user));
            }
        }
        threadWaitForVBlank();
    }

    return 0;
}
