/*
 * nds/arm7/source/main.c
 *
 * Dual-purpose NDS ARM7 firmware for Project Bifrost:
 *  1) Runs standard libnds/calico system services (VBlank, FIFO, power, touch, RTC).
 *  2) Drives the RTCom bridge over REG_RTC (0x04000138) to upload our ARM11
 *     plugin to TwlBg (0x00201000) and execute RPC commands at runtime.
 */

#include <nds.h>
#include <stdint.h>
#include <stdbool.h>
#include "bifrost_protocol.h"
#include "bifrost_arm11_blob.h"
#include "../../include_ipc.h"

/* Direct Seiko S-35180A serial RTC bus on NDS ARM7 (0x04000138) */
#define REG_RTC_RAW (*(volatile uint8_t *)0x04000138)

#define RTC_DATA_HI (1u << 0)
#define RTC_CLK_HI  (1u << 1)
#define RTC_CS_HI   (1u << 2)
#define RTC_DIR_OUT (1u << 4)
#define RTC_CFG_OUT (RTC_DIR_OUT | (1u << 5) | (1u << 6))
#define RTC_CFG_IN  ((1u << 5) | (1u << 6))

/* S-35180A MSB-first command bytes matching 3DS LGY_RTC +0x12 and +0x13:
 *   Reg 6 (CLKADJ = LGY_RTC +0x12, RTCom data/param byte): 0x66 W / 0x67 R
 *   Reg 7 (FREE   = LGY_RTC +0x13, RTCom command/ack)    : 0x6E W / 0x6F R
 */
#define RTC_CMD_WRITE_CLKADJ 0x66u
#define RTC_CMD_READ_CLKADJ  0x67u
#define RTC_CMD_WRITE_FREE   0x6Eu
#define RTC_CMD_READ_FREE    0x6Fu

static inline void rtc_delay(void) {
    /* ~3us settle delay on 33 MHz ARM7 */
    for (volatile int i = 0; i < 24; i++) {
        __asm__ volatile("nop");
    }
}

static void rtc_shift_out_msb(uint8_t byte_val) {
    for (int b = 7; b >= 0; b--) {
        uint8_t bit = (byte_val >> b) & 1u;
        REG_RTC_RAW = (uint8_t)(RTC_CFG_OUT | RTC_CS_HI | bit);
        rtc_delay();
        REG_RTC_RAW = (uint8_t)(RTC_CFG_OUT | RTC_CS_HI | RTC_CLK_HI | bit);
        rtc_delay();
    }
}

static void rtc_shift_out_lsb(uint8_t byte_val) {
    for (int b = 0; b < 8; b++) {
        uint8_t bit = (byte_val >> b) & 1u;
        REG_RTC_RAW = (uint8_t)(RTC_CFG_OUT | RTC_CS_HI | bit);
        rtc_delay();
        REG_RTC_RAW = (uint8_t)(RTC_CFG_OUT | RTC_CS_HI | RTC_CLK_HI | bit);
        rtc_delay();
    }
}

static uint8_t rtc_shift_in_lsb(void) {
    uint8_t out = 0;
    for (int b = 0; b < 8; b++) {
        REG_RTC_RAW = (uint8_t)(RTC_CFG_IN | RTC_CS_HI);
        rtc_delay();
        REG_RTC_RAW = (uint8_t)(RTC_CFG_IN | RTC_CS_HI | RTC_CLK_HI);
        rtc_delay();
        if (REG_RTC_RAW & RTC_DATA_HI) {
            out |= (uint8_t)(1u << b);
        }
    }
    return out;
}

static void rtc_write_reg1(uint8_t cmd_msb, uint8_t val) {
    int old_ime = enterCriticalSection();
    REG_RTC_RAW = RTC_CFG_OUT;
    rtc_delay();
    REG_RTC_RAW = (uint8_t)(RTC_CFG_OUT | RTC_CS_HI | RTC_CLK_HI);
    rtc_delay();

    rtc_shift_out_msb(cmd_msb);
    /* Note: 3dbrew documents LGY_RTC CLKADJ (+0x12) as bitswapped relative to FREE (+0x13) */
    if (cmd_msb == RTC_CMD_WRITE_CLKADJ) {
        rtc_shift_out_msb(val);
    } else {
        rtc_shift_out_lsb(val);
    }

    REG_RTC_RAW = RTC_CFG_OUT;
    rtc_delay();
    leaveCriticalSection(old_ime);
}

static uint8_t rtc_read_reg1(uint8_t cmd_msb) {
    int old_ime = enterCriticalSection();
    REG_RTC_RAW = RTC_CFG_OUT;
    rtc_delay();
    REG_RTC_RAW = (uint8_t)(RTC_CFG_OUT | RTC_CS_HI | RTC_CLK_HI);
    rtc_delay();

    rtc_shift_out_msb(cmd_msb);
    uint8_t raw = rtc_shift_in_lsb();

    REG_RTC_RAW = RTC_CFG_OUT;
    rtc_delay();
    leaveCriticalSection(old_ime);

    if (cmd_msb == RTC_CMD_READ_CLKADJ) {
        /* Reverse bits for bitswapped CLKADJ register */
        uint8_t rev = 0;
        for (int b = 0; b < 8; b++) {
            if (raw & (1u << b)) rev |= (uint8_t)(1u << (7 - b));
        }
        return rev;
    }
    return raw;
}

/*
 * Performs one RTCom request/ack step with ARM11 TwlBg (0x0031F328).
 * Waits up to `max_polls` (~2 VBlanks) so running inside melonDS on PC
 * times out gracefully without hanging the DS!
 */
static bool rtcom_exchange_step(uint8_t ctrl_byte, uint8_t param_byte, uint8_t *out_reply, int max_polls) {
    rtc_write_reg1(RTC_CMD_WRITE_CLKADJ, param_byte);
    rtc_write_reg1(RTC_CMD_WRITE_FREE,   ctrl_byte);

    for (int i = 0; i < max_polls; i++) {
        uint8_t st = rtc_read_reg1(RTC_CMD_READ_FREE);
        if (st == BIFROST_RTCOM_STAT_READY || st == BIFROST_RTCOM_STAT_DONE) {
            if (out_reply) {
                *out_reply = rtc_read_reg1(RTC_CMD_READ_CLKADJ);
            }
            return true;
        }
        swiDelay(400);
    }

    /* Cleanly clear FREE register on timeout (e.g. PC NDS emulator without ARM11) */
    rtc_write_reg1(RTC_CMD_WRITE_FREE, 0x00u);
    return false;
}

static void rtcom_end_transaction(void) {
    uint8_t dummy = 0;
    rtcom_exchange_step(BIFROST_RTCOM_CONT_END, 0x00u, &dummy, 256);
    rtc_write_reg1(RTC_CMD_WRITE_FREE, 0x00u);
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

static void arm7_fifo_val32_cb(u32 value32, void *userdata) {
    (void)userdata;
    s_pending_cmd = value32;
    s_has_cmd = true;
}

static void vblank_handler(void) {
    inputGetAndSend();
}

int main(void) {
    readUserSettings();
    ledBlink(0);

    irqInit();
    initClockIRQTimer(3);
    fifoInit();
    installSystemFIFO();

    irqSet(IRQ_VBLANK, vblank_handler);
    irqEnable(IRQ_VBLANK);

    fifoSetValue32Handler(FIFO_USER_01, arm7_fifo_val32_cb, NULL);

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
                fifoSendValue32(FIFO_USER_01, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_UPLOAD, ok ? 1 : 0, 0, ping_val));
            } else if (op == BIFROST_IPC_PING_ARM11) {
                uint8_t ping_val = 0, cnt_val = 0;
                bool ok = rtcom_exec_rpc1(BIFROST_RPC_PING, &ping_val);
                if (ok) {
                    rtcom_exec_rpc1(BIFROST_RPC_GET_CALL_COUNT, &cnt_val);
                }
                fifoSendValue32(FIFO_USER_01, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_PING, ok ? 1 : 0, cnt_val, ping_val));
            } else if (op == BIFROST_IPC_PROBE_LGYFB1) {
                uint8_t mask = 0, hfrm = 0;
                bool ok = rtcom_exec_rpc1(BIFROST_RPC_PROBE_LGYFB1, &mask);
                if (ok) {
                    rtcom_exec_rpc1(BIFROST_RPC_GET_LAST_FRAME_LO, &hfrm);
                }
                fifoSendValue32(FIFO_USER_01, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_PROBE, ok ? 1 : 0, hfrm, mask));
            } else if (op == BIFROST_IPC_SET_DMPGL_HOOK) {
                uint8_t enable = (uint8_t)(cmd & 1u);
                uint8_t rpc = enable ? BIFROST_RPC_ENABLE_DMPGL_HOOK : BIFROST_RPC_DISABLE_DMPGL_HOOK;
                uint8_t rep = 0;
                bool ok = rtcom_exec_rpc1(rpc, &rep);
                fifoSendValue32(FIFO_USER_01, BIFROST_PACK_IPC_REPLY(BIFROST_IPC_EVT_HOOK, ok ? 1 : 0, enable, rep));
            }
        }
        swiWaitForVBlank();
    }

    return 0;
}
