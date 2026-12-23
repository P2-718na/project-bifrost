/*
 * nds/arm9/source/main.c
 *
 * Project Bifrost — NDS ARM9 Generic GXFIFO Producer & Interactive 4-Stage
 * Hardware Debugger:
 *   [Default / B] Stage 1: Local DS 3D Preview (blasts genuine packed GXFIFO
 *                          words directly to 0x04000400 REG_GXFIFO)
 *   [Button A]    Stage 2: Upload ARM11 Plugin (0x00201000) & RTCom Ping
 *   [Button X]    Stage 3: Toggle High-Bandwidth VRAM_A (MODE_FB0) -> LGYFB1
 *                          15-bit GXFIFO stream & query ARM11 VRAM telemetry
 *   [Button Y]    Stage 4: Toggle Opt-in RAM-only TwlBg DMPGL 400x240 Hook
 *   [Button L/R]           Toggle Widescreen 15:9 (400x240) vs 4:3 (320x240) flag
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

static volatile bool     s_arm11_uploaded  = false;
static volatile bool     s_rtcom_ok        = false;
static volatile uint8_t  s_rtc_mode        = 0;
static volatile uint8_t  s_upload_step     = 0;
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
            s_rtc_mode       = (uint8_t)((aux >> 7) & 1u);
            s_upload_step    = (uint8_t)(aux & 0x7Fu);
            s_step_info      = res;
            break;
        case BIFROST_IPC_EVT_UPLOAD:
            s_rtc_mode       = (uint8_t)((aux >> 7) & 1u);
            s_upload_step    = 0;
            s_arm11_uploaded = (ok != 0u) && (res == BIFROST_RPC_ACK_MAGIC);
            s_last_ping_ack  = res;
            break;
        case BIFROST_IPC_EVT_PING:
            s_last_ping_ack  = res;
            s_arm11_calls    = aux;
            break;
        case BIFROST_IPC_EVT_PROBE:
            s_probe_mask     = res;
            s_hook_frames_lo = aux;
            break;
        case BIFROST_IPC_EVT_HOOK:
            s_dmpgl_hook_on  = (ok != 0u) && (aux != 0u) && (res == 0x3Au || res == 0x3Bu);
            s_last_hook_rc   = res;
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
    /* Map VRAM_A (0x06800000, 128KB) directly to Engine A LCD scanout -> LGYFB1 DMA */
    vramSetBankA(VRAM_A_LCD);
    videoSetMode(MODE_FB0);
}

int main(void) {
    defaultExceptionHandler();

    /* Bottom Screen = Interactive Diagnostic Console (uses VRAM_C so VRAM_A stays 100% free!) */
    videoSetModeSub(MODE_0_2D);
    vramSetBankC(VRAM_C_SUB_BG);
    consoleInit(NULL, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 0, false, true);

    pxiSetHandler(PxiChannel_User0, arm9_pxi_cb, NULL);

    TopOutputMode top_mode = TOP_MODE_LOCAL_3D;
    bool widescreen_15_9   = true;
    setup_local_ds_3d_mode();

    iprintf("\x1b[2J");
    iprintf("== PROJECT BIFROST (NDS->3DS) ==\n");
    iprintf("[A] Upload & Ping ARM11 RTCom\n");
    iprintf("[X] Toggle LGYFB1 VRAM_A Stream\n");
    iprintf("[B] Return to Local DS 3D\n");
    iprintf("[Y] Verify TwlBg Callsite Sig\n");
    iprintf("[L] Aspect: 400x240 / 320x240\n");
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
            if (!s_arm11_uploaded) {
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
            if (!s_arm11_uploaded) {
                s_last_hook_rc = 0xAAu; /* need [A] upload first */
            } else {
                uint32_t next_state = s_dmpgl_hook_on ? 0u : 1u;
                pxiSend(PxiChannel_User0, BIFROST_IPC_SET_DMPGL_HOOK | next_state);
            }
        }
        if (kDown & (KEY_L | KEY_R)) {
            widescreen_15_9 = !widescreen_15_9;
        }

        /* 1. Build genuine packed DS GXFIFO command stream for this frame */
        size_t gx_words = bifrost_build_demo_gxfifo_frame(s_gxfifo_buf, 1024, angle);
        uint16_t gx_bytes = (uint16_t)(gx_words * sizeof(uint32_t));
        angle += 1.5f;
        if (angle >= 360.0f) angle -= 360.0f;

        /* 2. Dispatch either to local DS Geometry Engine or 15-bit VRAM_A -> LGYFB1 DMA */
        if (top_mode == TOP_MODE_LOCAL_3D) {
            for (size_t i = 0; i < gx_words; i++) {
                REG_GXFIFO_RAW = s_gxfifo_buf[i];
            }
        } else {
            uint16_t flags = BIFROST_FLAG_FRAME_END |
                (widescreen_15_9 ? BIFROST_FLAG_WIDESCREEN_15_9 : BIFROST_FLAG_PILLARBOX_4_3);

            /* Flush CPU data cache after encoding into VRAM_A (0x06800000) */
            bifrost_encode_vram_frame(
                VRAM_A,
                BIFROST_PKT_GXFIFO,
                flags,
                frame,
                s_gxfifo_buf,
                gx_bytes
            );
            DC_FlushRange(VRAM_A, BIFROST_VRAM_PIXELS * sizeof(uint16_t));

            /* Poll ARM11 LGYFB1 VRAM probe once every 30 frames when connected */
            if (s_arm11_uploaded && (frame % 30u == 15u)) {
                pxiSend(PxiChannel_User0, BIFROST_IPC_PROBE_LGYFB1);
            }
        }

        swiWaitForVBlank();
        frame++;

        if ((frame & 3u) == 0u || s_upload_step > 0u) {
            iprintf("\x1b[9;1HMode     : %-20s",
                (top_mode == TOP_MODE_LOCAL_3D) ? "LOCAL DS 3D (256p)" : "LGYFB1 VRAM_A 15-bit");
            iprintf("\x1b[10;1HAspect   : %-20s",
                widescreen_15_9 ? "400x240 Widescreen" : "320x240 Exact 4:3");
            iprintf("\x1b[11;1HGX Stream: %u w (%u B)      ", (unsigned)gx_words, (unsigned)gx_bytes);
            iprintf("\x1b[12;1HFrame    : %-12lu", (unsigned long)frame);

            if (s_arm11_uploaded) {
                iprintf("\x1b[14;1HARM11 RPC:\x1b[32mON 0x%02X M%u #%-3u\x1b[39m  ",
                    (unsigned)s_last_ping_ack, (unsigned)s_rtc_mode, (unsigned)s_arm11_calls);
            } else if (s_upload_step > 0u) {
                iprintf("\x1b[14;1HARM11 RPC:\x1b[33mSTEP %u/4 M%u r%02X\x1b[39m  ",
                    (unsigned)s_upload_step, (unsigned)s_rtc_mode, (unsigned)s_step_info);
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
            iprintf("\x1b[17;1HPXI / Key: rx=%-3lu e=%u k=%04lX ",
                (unsigned long)s_pxi_rx_cnt, (unsigned)s_last_evt, (unsigned long)last_keys);
        }
    }

    return 0;
}
