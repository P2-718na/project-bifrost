/*
 * nds/arm9/source/main.c
 *
 * Project Bifrost — NDS ARM9 Generic GXFIFO Producer & Interactive
 * Hardware Debugger (with build-time embedded ARM11 RTCom plugin + PEEK32):
 *   [Default / B] Stage 1: Local DS 3D Preview (REG_GXFIFO)
 *   [Button A]    Stage 2: Connect & Ping embedded ARM11 RTCom plugin
 *   [Button X]    Stage 3: Toggle VRAM_A (MODE_FB0) -> LGYFB1 15-bit stream
 *   [Button Y]    Stage 4: Read-only TwlBg callsite signature check
 *   [SELECT]               Cycle & run live ARM11 PEEK32 memory reader
 *   [Button L/R]           Toggle Widescreen 15:9 (400x240) / 4:3 (320x240)
 */

#include <calico.h>
#include <nds.h>
#include <nds/arm9/exceptions.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "bifrost_demo_scene.h"
#include "../../include_ipc.h"

#define REG_GXFIFO_RAW (*(volatile uint32_t *)0x04000400)

typedef enum {
    TOP_MODE_LOCAL_3D = 0,
    TOP_MODE_LGYFB1_STREAM = 1
} TopOutputMode;

static const uint32_t k_peek_addrs[BIFROST_PEEK_PRESET_COUNT] = {
    0x0020200Cu, /* 0: g_vram_hit_addr            */
    0x0020202Cu, /* 1: g_decoded_magic ('BFR1')   */
    0x00202020u, /* 2: Red pixel                  */
    0x00202024u, /* 3: Green pixel                */
    0x00202028u, /* 4: raw P8                     */
    0x00202040u, /* 5: Stage 4a swap_frames       */
    0x00202044u, /* 6: Stage 4a top_fb_va         */
    0x00202048u, /* 7: Stage 4a top_stride        */
    0x0020204Cu, /* 8: Stage 4a top_format        */
    0x00202050u, /* 9: Stage 4a bfr1_status       */
    0x00202054u  /* 10: Stage 4a bfr1_frame_id    */
};

static volatile bool     s_arm11_connected = false;
static volatile bool     s_rtcom_ok        = false;
static volatile uint8_t  s_rtc_mode        = 0;
static volatile uint8_t  s_connect_step    = 0;
static volatile uint8_t  s_step_info       = 0;
static volatile uint8_t  s_last_ping_ack   = 0;
static volatile uint8_t  s_arm11_calls     = 0;
static volatile uint8_t  s_probe_mask      = 0;
static volatile uint8_t  s_hook_frames_lo  = 0;
static volatile bool     s_dmpgl_hook_on   = false;
static volatile uint8_t  s_last_hook_rc    = 0;
static volatile uint8_t  s_last_evt        = 0;
static volatile uint8_t  s_last_aux        = 0;
static volatile uint8_t  s_last_res        = 0;
static volatile uint32_t s_pxi_rx_cnt      = 0;

static volatile uint8_t  s_peek_idx        = 0;
static volatile bool     s_peek_started    = false;
static volatile bool     s_peek_auto_vram  = false;
static volatile bool     s_peek_ok         = false;
static volatile bool     s_peek_has_val    = false;
static volatile uint32_t s_peek_val_lo     = 0;
static volatile uint32_t s_peek_val        = 0;

static uint32_t s_gxfifo_buf[1024];

static void arm9_pxi_cb(void *user, u32 val) {
    (void)user;
    uint8_t evt = (uint8_t)((val >> 20) & 0x0Fu);
    uint8_t ok  = (uint8_t)((val >> 16) & 0x01u);
    uint8_t aux = (uint8_t)((val >>  8) & 0xFFu);
    uint8_t res = (uint8_t)(val & 0xFFu);

    s_rtcom_ok = (ok != 0u);
    s_last_evt = evt;
    s_last_aux = aux;
    s_last_res = res;
    s_pxi_rx_cnt++;

    switch (evt) {
        case BIFROST_IPC_EVT_STEP:
            s_rtc_mode        = (uint8_t)((aux >> 7) & 1u);
            s_connect_step    = (uint8_t)(aux & 0x7Fu);
            s_step_info       = res;
            break;
        case BIFROST_IPC_EVT_UPLOAD:
            s_rtc_mode        = (uint8_t)((aux >> 7) & 1u);
            s_connect_step    = 0;
            s_arm11_connected = (ok != 0u) && (res == BIFROST_RPC_ACK_MAGIC);
            s_last_ping_ack   = res;
            break;
        case BIFROST_IPC_EVT_PING:
            s_last_ping_ack   = res;
            s_arm11_calls     = aux;
            break;
        case BIFROST_IPC_EVT_PROBE:
            s_probe_mask      = res;
            s_hook_frames_lo  = aux;
            if ((ok != 0u) && (res & BIFROST_PROBE_FOUND_SYNC) && !s_peek_started) {
                s_peek_auto_vram = true;
            }
            break;
        case BIFROST_IPC_EVT_HOOK:
            s_dmpgl_hook_on   = (ok != 0u) && (aux != 0u) && (res == 0x3Au || res == 0x3Bu);
            s_last_hook_rc    = res;
            break;
        case BIFROST_IPC_EVT_PEEK_LO:
            s_peek_val_lo     = (((uint32_t)aux) << 8) | (uint32_t)res;
            break;
        case BIFROST_IPC_EVT_PEEK_HI:
            s_peek_has_val    = true;
            s_peek_ok         = (ok != 0u);
            if (ok != 0u) {
                s_peek_val    = ((((uint32_t)aux) << 24) | (((uint32_t)res) << 16)) | s_peek_val_lo;
            } else {
                s_peek_val    = (uint32_t)res;
            }
            break;
        default:
            break;
    }
}

static void setup_local_ds_3d_mode(void) {
    vramSetBankA(VRAM_A_LCD);
    videoSetMode(MODE_0_3D);
    glInit();
    glEnable(GL_ANTIALIAS);
    glClearColor(2, 2, 4, 31);
    glClearPolyID(63);
    glClearDepth(0x7FFF);
    glViewport(0, 0, 255, 191);
}

static void setup_lgyfb1_vram_tunnel_mode(void) {
    vramSetBankA(VRAM_A_LCD);
    videoSetMode(MODE_FB0);
}

int main(void) {
    defaultExceptionHandler();

    videoSetModeSub(MODE_0_2D);
    vramSetBankC(VRAM_C_SUB_BG);
    consoleInit(NULL, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 0, false, true);

    pxiSetHandler(PxiChannel_User0, arm9_pxi_cb, NULL);

    TopOutputMode top_mode = TOP_MODE_LOCAL_3D;
    bool widescreen_15_9   = true;
    setup_local_ds_3d_mode();

    iprintf("\x1b[2J");
    iprintf("== PROJECT BIFROST (NDS->3DS) ==\n");
    iprintf("[A] Connect & Ping ARM11 (Emb)\n");
    iprintf("[X] Toggle LGYFB1 VRAM_A Stream\n");
    iprintf("[B] Return to Local DS 3D\n");
    iprintf("[Y] Verify TwlBg Callsite Sig\n");
    iprintf("[SEL] Peek32 ARM11 Addr\n");
    iprintf("[L/R] Aspect: 400x240 / 320x240\n");
    iprintf("--------------------------------");

    uint32_t frame = 0;
    uint32_t last_keys = 0;
    float angle = 0.0f;

    while (pmMainLoop()) {
        scanKeys();
        uint32_t kDown = keysDown();
        if (kDown != 0u) {
            last_keys = kDown;
        }

        if (kDown & KEY_A) {
            if (!s_arm11_connected) {
                pxiSend(PxiChannel_User0, BIFROST_IPC_UPLOAD_PLUGIN);
            } else {
                pxiSend(PxiChannel_User0, BIFROST_IPC_PING_ARM11);
            }
        }
        if (kDown & KEY_B) {
            if (top_mode != TOP_MODE_LOCAL_3D) {
                top_mode = TOP_MODE_LOCAL_3D;
                setup_local_ds_3d_mode();
            }
        }
        if (kDown & KEY_X) {
            if (top_mode == TOP_MODE_LOCAL_3D) {
                top_mode = TOP_MODE_LGYFB1_STREAM;
                setup_lgyfb1_vram_tunnel_mode();
            } else {
                top_mode = TOP_MODE_LOCAL_3D;
                setup_local_ds_3d_mode();
            }
        }
        if (kDown & KEY_Y) {
            if (!s_arm11_connected) {
                s_last_hook_rc = 0xAAu;
            } else {
                uint32_t next_state = s_dmpgl_hook_on ? 0u : 1u;
                pxiSend(PxiChannel_User0, BIFROST_IPC_SET_DMPGL_HOOK | next_state);
            }
        }
        if (kDown & KEY_SELECT) {
            if (s_arm11_connected) {
                uint8_t next_idx = s_peek_started
                    ? (uint8_t)((s_peek_idx + 1u) % BIFROST_PEEK_PRESET_COUNT)
                    : 0u;
                s_peek_started = true;
                s_peek_idx = next_idx;
                pxiSend(PxiChannel_User0, BIFROST_IPC_PEEK32 | next_idx);
            }
        }
        if (kDown & (KEY_L | KEY_R)) {
            widescreen_15_9 = !widescreen_15_9;
        }

        if (s_peek_auto_vram && s_arm11_connected) {
            s_peek_auto_vram = false;
            s_peek_started = true;
            s_peek_idx = BIFROST_PEEK_VRAM_HIT_ADDR;
            pxiSend(PxiChannel_User0, BIFROST_IPC_PEEK32 | BIFROST_PEEK_VRAM_HIT_ADDR);
        }

        size_t gx_words = bifrost_build_demo_gxfifo_frame(s_gxfifo_buf, 1024, angle);
        uint16_t gx_bytes = (uint16_t)(gx_words * sizeof(uint32_t));
        angle += 1.5f;
        if (angle >= 360.0f) angle -= 360.0f;

        if (top_mode == TOP_MODE_LOCAL_3D) {
            for (size_t i = 0; i < gx_words; i++) {
                REG_GXFIFO_RAW = s_gxfifo_buf[i];
            }
            swiWaitForVBlank();
        } else {
            uint16_t flags = BIFROST_FLAG_FRAME_END |
                (widescreen_15_9 ? BIFROST_FLAG_WIDESCREEN_15_9 : BIFROST_FLAG_PILLARBOX_4_3);

            /* Wait for VBlank first so VRAM_A is updated & flushed before scanline 0 */
            swiWaitForVBlank();
            bifrost_encode_vram_frame(
                VRAM_A,
                BIFROST_PKT_GXFIFO,
                flags,
                frame,
                s_gxfifo_buf,
                gx_bytes
            );
            DC_FlushRange(VRAM_A, 4096u);

            if (s_arm11_connected && (frame % 30u == 15u)) {
                pxiSend(PxiChannel_User0, BIFROST_IPC_PROBE_LGYFB1);
            }
        }

        frame++;

        if ((frame & 3u) == 0u || s_connect_step > 0u) {
            iprintf("\x1b[9;1HMode     : %-20s",
                (top_mode == TOP_MODE_LOCAL_3D) ? "LOCAL DS 3D (256p)" : "LGYFB1 VRAM_A 15-bit");
            iprintf("\x1b[10;1HAspect   : %-20s",
                widescreen_15_9 ? "400x240 Widescreen" : "320x240 Exact 4:3");
            iprintf("\x1b[11;1HGX Stream: %u w (%u B)      ", (unsigned)gx_words, (unsigned)gx_bytes);
            iprintf("\x1b[12;1HFrame    : %-12lu", (unsigned long)frame);

            if (s_arm11_connected) {
                iprintf("\x1b[14;1HARM11 RPC:\x1b[32mON 0x%02X M%u #%-3u\x1b[39m  ",
                    (unsigned)s_last_ping_ack, (unsigned)s_rtc_mode, (unsigned)s_arm11_calls);
            } else if (s_connect_step > 0u) {
                iprintf("\x1b[14;1HARM11 RPC:\x1b[33mSTEP %u/2 M%u r%02X\x1b[39m  ",
                    (unsigned)s_connect_step, (unsigned)s_rtc_mode, (unsigned)s_step_info);
            } else if (s_pxi_rx_cnt > 0u) {
                iprintf("\x1b[14;1HARM11 RPC:\x1b[31mERR %u s%02X r%02X\x1b[39m   ",
                    s_rtcom_ok ? 1u : 0u, (unsigned)s_last_aux, (unsigned)s_last_res);
            } else {
                iprintf("\x1b[14;1HARM11 RPC:\x1b[33mWAIT / press [A]\x1b[39m ");
            }

            const char *sig_label = "OFF     ";
            if (s_last_hook_rc == 0x3Au) {
                sig_label = "\x1b[32mN3DS SIG\x1b[39m";
            } else if (s_last_hook_rc == 0x3Bu) {
                sig_label = "\x1b[32mO3DS SIG\x1b[39m";
            } else if (s_last_hook_rc == 0xFEu) {
                sig_label = "\x1b[31mMISMATCH\x1b[39m";
            } else if (s_last_hook_rc == 0xAAu) {
                sig_label = "\x1b[33mNEED [A]\x1b[39m";
            } else if (s_last_hook_rc == 0x31u) {
                sig_label = "OFF     ";
            }

            iprintf("\x1b[15;1HLGYFB1   : S=%d T=%d B=%d        ",
                (s_probe_mask & BIFROST_PROBE_FOUND_SYNC)   ? 1 : 0,
                (s_probe_mask & BIFROST_PROBE_MORTON_TILED) ? 1 : 0,
                (s_probe_mask & BIFROST_PROBE_FOUND_MAGIC)  ? 1 : 0);
            iprintf("\x1b[16;1HTwlBg Sig: %s rc=%02X F=%-3u  ",
                sig_label,
                (unsigned)s_last_hook_rc, (unsigned)s_hook_frames_lo);

            uint32_t peek_addr = k_peek_addrs[s_peek_idx];
            if (s_peek_has_val && s_peek_ok) {
                iprintf("\x1b[17;1HPeek32   : %08lX=%08lX",
                    (unsigned long)(peek_addr & ~3u), (unsigned long)s_peek_val);
            } else if (s_peek_has_val) {
                iprintf("\x1b[17;1HPeek32   :\x1b[31mERR r%02lX @%08lX\x1b[39m",
                    (unsigned long)s_peek_val, (unsigned long)(peek_addr & ~3u));
            } else {
                iprintf("\x1b[17;1HPeek32   : %08lX [SEL]   ",
                    (unsigned long)(peek_addr & ~3u));
            }

            iprintf("\x1b[18;1HPXI / Key: rx=%-3lu e=%u k=%04lX ",
                (unsigned long)s_pxi_rx_cnt, (unsigned)s_last_evt, (unsigned long)last_keys);
        }
    }

    return 0;
}
