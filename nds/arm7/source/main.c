/*
 * nds/arm7/source/main.c
 *
 * Dual-purpose NDS ARM7 firmware for Project Bifrost (calico / libnds v2):
 *  1) Runs standard calico system servers (keypad, VBlank, RTC, PM, block, touch).
 *  2) Drives the TWPatch RTCom bridge via calico's RTC API
 *     (RtcReg_ClockAdj / RtcReg_User) to communicate with our build-time
 *     embedded Thumb-1 ARM11 plugin inside TwlBg.cxi .text (no runtime upload,
 *     no svc 0x7A, no L1 D/I-cache coherency issues).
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
#include "../../include_ipc.h"

/*
 * RTCom endpoints in TwlBg:
 *   - Old 3DS TwlBg.cxi     : RTCom @ 0x0031F328 (embedded plugin @ 0x003026BD)
 *   - New 3DS TwlBg_n3ds.cxi: RTCom @ 0x0031F580 (embedded plugin @ 0x00302729)
 *
 * Register mapping (matches LGY_RTC +0x12 and +0x13):
 *   - RtcReg_ClockAdj (0x6) = LGY_RTC +0x12 (RTCom data/param & return byte)
 *   - RtcReg_User     (0x7) = LGY_RTC +0x13 (RTCom control/ack byte)
 */
static bool    s_rtc_bitrev    = true;
static uint8_t s_last_rtc_user = 0x00u;

static const uint32_t k_peek_addrs[BIFROST_PEEK_PRESET_COUNT] = {
    0x0020200Cu, /* 0: g_vram_hit_addr            */
    0x0020202Cu, /* 1: g_decoded_magic ('BFR1')   */
    0x00202020u, /* 2: Red pixel (*(hit + 4))     */
    0x00202024u, /* 3: Green pixel (*(hit + 16))  */
    0x00202028u, /* 4: raw P8 (*(hit + 0x100))    */
    0x00202040u, /* 5: Stage 4a swap_frames       */
    0x00202044u, /* 6: Stage 4a top_fb_va         */
    0x00202048u, /* 7: Stage 4a top_stride        */
    0x0020204Cu, /* 8: Stage 4a top_format        */
    0x00202050u, /* 9: Stage 4 bfr1_status        */
    0x00202054u, /* 10: Stage 4 bfr1_frame_id     */
    0x0020205Cu, /* 11: Stage 4 bfr1_crc_ok_cnt   */
    0x00202070u, /* 12: Stage 4 tri_count         */
    0x00202078u, /* 13: Stage 4c psc_spins        */
    0x0020207Cu, /* 14: Stage 4c p3d_spins        */
    0x00202080u, /* 15: Stage 4c ppf_spins        */
    0x00202098u, /* 16: TwlBg ExpHeap A free VA   */
    0x0020209Cu, /* 17: TwlBg ExpHeap A free size */
    0x002020A0u, /* 18: TwlBg ExpHeap B free VA   */
    0x002020A4u, /* 19: TwlBg ExpHeap B free size */
    0x002020A8u, /* 20: Stage 4c stage_marker     */
    0x002020E4u, /* 21: Peak post-frame cb ticks  */
    0x002020E8u, /* 22: Cooperative slice yields  */
    0x002020ECu, /* 23: Last post-frame cb ticks  */
    0x002020F0u, /* 24: Completed rendered frames */
    0x002020F4u, /* 25: Probe 1M-iter clock ticks */
    0x002020F8u, /* 26: Peak swap_hook ticks      */
    0x002020FCu, /* 27: Last swap_hook ticks      */
    0x00202100u, /* 28: Peak DS-VBlank span ticks */
    0x00202104u  /* 29: Late 3DS VSync skip count */
};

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

/*
 * Multi-step CMD 0x44 PEEK32:
 *   step 0    : 0x40 -> echoes 0x40
 *   steps 1..4: addr LE bytes -> echoes each byte; step 4 reads *(u32*)(addr & ~3)
 *   steps 5..8: 0x00 -> returns val LE bytes 0..3
 */
static bool rtcom_peek32(uint32_t addr, uint32_t *out_val) {
    uint8_t rep = 0;
    if (!rtcom_exchange_step(BIFROST_RTCOM_CMD_EXEC, BIFROST_RPC_PEEK32, &rep, 3000)) {
        rtcom_end_transaction();
        return false;
    }
    if (rep != BIFROST_RPC_PEEK32) {
        rtcom_end_transaction();
        return false;
    }
    for (int i = 0; i < 4; i++) {
        uint8_t b = (uint8_t)((addr >> (i * 8)) & 0xFFu);
        if (!rtcom_exchange_step(BIFROST_RTCOM_CONT_NEXT, b, &rep, 2000)) {
            rtcom_end_transaction();
            return false;
        }
        /* Verify echoed address byte on ALL 4 steps (0..3) so .L_err (0xEE) aborts immediately */
        if (rep != b) {
            rtcom_end_transaction();
            return false;
        }
    }
    uint32_t val = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t b = 0;
        if (!rtcom_exchange_step(BIFROST_RTCOM_CONT_NEXT, 0x00u, &b, 2000)) {
            rtcom_end_transaction();
            return false;
        }
        val |= ((uint32_t)b) << (i * 8);
    }
    rtcom_end_transaction();
    if (out_val) {
        *out_val = val;
    }
    return true;
}

static void emit_step(uint8_t mode_bit, uint8_t step_num, uint8_t ok, uint8_t info) {
    pxiSend(
        PxiChannel_User0,
        BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_STEP, ok, mode_bit | step_num, info)
    );
    for (int f = 0; f < 3; f++) {
        threadWaitForVBlank();
    }
}

/*
 * Verifies connectivity with the build-time embedded ARM11 plugin:
 *   Step 1: Keepalive (CMD 0x83 -> 0x82, auto-detects bitrev vs raw polarity)
 *   Step 2: Exec Ping (CMD 0x44, 0x10 -> 0xB1)
 */
static bool rtcom_connect_embedded_plugin(uint8_t *out_aux, uint8_t *out_val) {
    uint8_t dummy = 0;

    /* Step 1: Safe Keepalive (CMD 0x83 -> expects 0x82) */
    s_rtc_bitrev = true;
    emit_step(0x80u, 1u, 1u, 0x00u);

    bool ka_ok = rtcom_exchange_step(BIFROST_RTCOM_CMD_KEEPALIVE, 0x00u, &dummy, 600);
    if (ka_ok) {
        rtcom_end_transaction();
    } else {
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

    /* Step 2: Execute embedded Thumb-1 plugin via CMD 0x44 PING (0x10 -> 0xB1) */
    emit_step(mode_bit, 2u, 1u, BIFROST_RTCOM_STAT_DONE);

    uint8_t ping_val = 0;
    if (!rtcom_exec_rpc1(BIFROST_RPC_PING, &ping_val)) {
        *out_aux = mode_bit | 2u;
        *out_val = s_last_rtc_user;
        return false;
    }

    *out_aux = mode_bit | 2u;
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
    envReadNvramSettings();
    keypadStartExtServer();

    lcdSetIrqMask(DISPSTAT_IE_ALL, DISPSTAT_IE_VBLANK);
    irqEnable(IRQ_VBLANK);

    rtcInit();
    rtcSyncTime();

    pmInit();
    blkInit();

    touchInit();
    touchStartServer(80, MAIN_THREAD_PRIO);

    pxiSetHandler(PxiChannel_User0, arm7_pxi_cb, NULL);

    while (pmMainLoop()) {
        if (s_has_cmd) {
            uint32_t cmd = s_pending_cmd;
            s_has_cmd = false;

            uint32_t op = cmd & BIFROST_IPC_CMD_MASK;
            if (op == BIFROST_IPC_UPLOAD_PLUGIN) {
                uint8_t aux = 0, val = 0;
                bool ok = rtcom_connect_embedded_plugin(&aux, &val);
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
            } else if (op == BIFROST_IPC_PEEK32 || op == BIFROST_IPC_TELEM_POLL) {
                uint8_t idx = (uint8_t)(cmd & 0xFFu);
                if (idx >= BIFROST_PEEK_PRESET_COUNT) {
                    idx = 0u;
                }
                uint8_t evt_lo = (op == BIFROST_IPC_TELEM_POLL) ? BIFROST_IPC_EVT_TELEM_LO : BIFROST_IPC_EVT_PEEK_LO;
                uint8_t evt_hi = (op == BIFROST_IPC_TELEM_POLL) ? BIFROST_IPC_EVT_TELEM_HI : BIFROST_IPC_EVT_PEEK_HI;
                uint32_t val = 0;
                bool ok = rtcom_peek32(k_peek_addrs[idx] & ~3u, &val);
                if (ok) {
                    pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(
                        evt_lo, 1u,
                        (uint8_t)((val >> 8) & 0xFFu),
                        (uint8_t)(val & 0xFFu)));
                    pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(
                        evt_hi, 1u,
                        (uint8_t)((val >> 24) & 0xFFu),
                        (uint8_t)((val >> 16) & 0xFFu)));
                } else {
                    pxiSend(PxiChannel_User0, BIFROST_PACK_IPC_REPLY(
                        evt_hi, 0u, idx, s_last_rtc_user));
                }
            }
        }
        threadWaitForVBlank();
    }

    return 0;
}
