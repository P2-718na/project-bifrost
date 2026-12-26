/*
 * nds/arm9/source/main.c
 *
 * Project Bifrost — NDS ARM9 Generic GXFIFO Producer & Interactive
 * Hardware Debugger (with build-time embedded ARM11 RTCom plugin + Telemetry HUD):
 *   [Default / B] Stage 1: Local DS 3D Preview (REG_GXFIFO)
 *   [Button A]    Stage 2: Connect & Ping embedded ARM11 RTCom plugin
 *   [Button X]    Stage 3/4: Toggle VRAM_A (MODE_FB0) -> LGYFB1 15-bit stream
 *   [Button Y]    Stage 4: Read-only TwlBg callsite signature check
 *   [START]       Stage 4: Cycle ARM11 diagnostic Stage Gate (G0..G3)
 *   [SELECT]               Cycle & run live ARM11 PEEK32 memory reader
 *   [Button L/R]           Toggle Widescreen 15:9 (400x240) / 4:3 (320x240)
 *   [LEFT / RIGHT]         Cycle interactive 3D test scenes
 */

#include <calico.h>
#include <nds.h>
#include <nds/arm9/exceptions.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "bifrost_texture.h"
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
    0x00202040u, /* 5: Stage 4 swap_frames        */
    0x00202044u, /* 6: Stage 4 top_fb_va          */
    0x00202048u, /* 7: Stage 4 top_stride         */
    0x0020204Cu, /* 8: Stage 4 top_format         */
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

static const char *const k_peek_labels[BIFROST_PEEK_PRESET_COUNT] = {
    "VramHit ", "Bfr1Mag ", "HitRed  ", "HitGrn  ",
    "HitP8   ", "SwapFrm ", "TopFbVa ", "TopStrd ",
    "TopFmt  ", "Bfr1St  ", "Bfr1Frm ", "CrcOk   ",
    "TriCnt  ", "PscSpin ", "P3dSpin ", "PpfSpin ",
    "FreeA Va", "FreeA Sz", "FreeB Va", "FreeB Sz",
    "StageMrk", "CbPeak  ", "Yields  ", "CbLast  ",
    "RndFrm  ", "ClkTick ", "SwPeak  ", "SwLast  ",
    "SpanPk  ", "LateSkp "
};

#define TELEM_POLL_COUNT 7u
static const uint8_t k_telem_presets[TELEM_POLL_COUNT] = {
    BIFROST_PEEK_SWAP_FRAMES,
    BIFROST_PEEK_CRC_OK_CNT,
    BIFROST_PEEK_BFR1_STATUS,
    BIFROST_PEEK_TRI_COUNT,
    BIFROST_PEEK_PSC_SPINS,
    BIFROST_PEEK_P3D_SPINS,
    BIFROST_PEEK_PPF_SPINS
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

/* Unified RTCom IPC in-flight lock (prevents colliding ARM7 single-slot commands) */
static volatile bool     s_ipc_in_flight   = false;
static volatile uint32_t s_ipc_sent_frm    = 0;

/* Manual [SELECT] PEEK32 state */
static volatile uint8_t  s_peek_idx        = 0;
static volatile bool     s_peek_started    = false;
static volatile bool     s_peek_auto_vram  = false;
static volatile bool     s_peek_ok         = false;
static volatile bool     s_peek_has_val    = false;
static volatile uint32_t s_peek_val_lo     = 0;
static volatile uint32_t s_peek_val        = 0;

/* Background auto-polled ARM11 telemetry state */
static volatile uint8_t  s_telem_slot      = 0;
static volatile uint32_t s_telem_val_lo    = 0;
static volatile uint32_t s_telem_vals[TELEM_POLL_COUNT];
static volatile bool     s_telem_has_data  = false;
static volatile uint32_t s_telem_pair_seq  = 0;
static uint32_t          s_last_fps_seq    = 0;
static volatile bool     s_fps_seeded      = false;
static volatile uint32_t s_prev_swap       = 0;
static volatile uint32_t s_prev_crc        = 0;
static volatile uint32_t s_prev_fps_frm    = 0;
static volatile uint32_t s_arm11_fps_x10   = 0;
static volatile uint32_t s_arm11_crc_pct   = 0;

static uint32_t s_gxfifo_buf[1024];
static uint8_t  s_tex_delta[4096];
static uint8_t  s_bundle_buf[6144];
static uint16_t s_vram_stage[4096] __attribute__((aligned(4)));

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
            s_ipc_in_flight   = false;
            s_rtc_mode        = (uint8_t)((aux >> 7) & 1u);
            s_connect_step    = 0;
            s_arm11_connected = (ok != 0u) && (res == BIFROST_RPC_ACK_MAGIC);
            s_last_ping_ack   = res;
            break;
        case BIFROST_IPC_EVT_PING:
            s_ipc_in_flight   = false;
            s_last_ping_ack   = res;
            s_arm11_calls     = aux;
            break;
        case BIFROST_IPC_EVT_PROBE:
            s_ipc_in_flight   = false;
            s_probe_mask      = res;
            s_hook_frames_lo  = aux;
            if ((ok != 0u) && (res & BIFROST_PROBE_FOUND_SYNC) && !s_peek_started) {
                s_peek_auto_vram = true;
            }
            break;
        case BIFROST_IPC_EVT_HOOK:
            s_ipc_in_flight   = false;
            s_dmpgl_hook_on   = (ok != 0u) && (aux != 0u) && (res == 0x3Au || res == 0x3Bu);
            s_last_hook_rc    = res;
            break;
        case BIFROST_IPC_EVT_PEEK_LO:
            s_peek_val_lo     = (((uint32_t)aux) << 8) | (uint32_t)res;
            break;
        case BIFROST_IPC_EVT_PEEK_HI:
            s_ipc_in_flight   = false;
            s_peek_has_val    = true;
            s_peek_ok         = (ok != 0u);
            if (ok != 0u) {
                s_peek_val    = ((((uint32_t)aux) << 24) | (((uint32_t)res) << 16)) | s_peek_val_lo;
            } else {
                s_peek_val    = (uint32_t)res;
            }
            break;
        case BIFROST_IPC_EVT_TELEM_LO:
            s_telem_val_lo    = (((uint32_t)aux) << 8) | (uint32_t)res;
            break;
        case BIFROST_IPC_EVT_TELEM_HI:
            s_ipc_in_flight   = false;
            if (ok != 0u) {
                uint32_t full = ((((uint32_t)aux) << 24) | (((uint32_t)res) << 16)) | s_telem_val_lo;
                s_telem_vals[s_telem_slot] = full;
                s_telem_has_data = true;
                if (s_telem_slot == 1u) {
                    s_telem_pair_seq++;
                }
            }
            s_telem_slot = (uint8_t)((s_telem_slot + 1u) % TELEM_POLL_COUNT);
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
    dmaFillHalfWords(0, VRAM_A, 256u * 192u * 2u);
    videoSetMode(MODE_FB0);
}

static const char *bfr1_status_label(uint32_t st) {
    switch ((int32_t)st) {
        case BIFROST_OK:               return "OK  ";
        case BIFROST_ERR_NULL_ARG:     return "NULL";
        case BIFROST_ERR_TOO_LARGE:    return "SIZE";
        case BIFROST_ERR_NO_SYNC:      return "NOSY";
        case BIFROST_ERR_BAD_MAGIC:    return "MAG!";
        case BIFROST_ERR_BAD_VERSION:  return "VER!";
        case BIFROST_ERR_CRC_MISMATCH: return "CRC!";
        default:                       return "ERR?";
    }
}

static const char *stage_gate_label(uint8_t gate) {
    switch (gate & 3u) {
        case 0u: return "G0:CLR-ONLY";
        case 1u: return "G1:CPU-ONLY";
        case 2u: return "G2:3D-NOTEX";
        default: return "G3:FULL-3D ";
    }
}

static const char *stress_mode_label(uint8_t mode) {
    switch (mode & 3u) {
        case 1u: return "A:Sync40ms";
        case 2u: return "B:Asyn40ms";
        case 3u: return "C:BankB40m";
        default: return "OFF       ";
    }
}

int main(void) {
    defaultExceptionHandler();

    videoSetModeSub(MODE_0_2D);
    vramSetBankC(VRAM_C_SUB_BG);
    consoleInit(NULL, 0, BgType_Text4bpp, BgSize_T_256x256, 31, 0, false, true);

    pxiSetHandler(PxiChannel_User0, arm9_pxi_cb, NULL);

    TopOutputMode top_mode       = TOP_MODE_LOCAL_3D;
    BifrostDemoSceneId scene_id  = BIFROST_SCENE_CUBE_PYRAMID;
    bool widescreen_15_9         = true;
    uint8_t stage_gate           = 0u; /* Starts at G0 (safe clear + transfer) */
    uint8_t stress_mode          = 0u; /* 0=OFF, 1=A:Sync40, 2=B:Asyn40, 3=C:BankB40 */
    setup_local_ds_3d_mode();

    iprintf("\x1b[2J");
    iprintf("\x1b[0;0H== PROJECT BIFROST (NDS->3DS) ==");
    iprintf("\x1b[1;0H[A] ARM11  [X] Stream  [B] Local");
    iprintf("\x1b[2;0H[L/R]Rat [</>]Scn [U/D]Prb      ");
    iprintf("\x1b[3;0H[START] Gate [Y] Sig [SEL] Peek ");
    iprintf("\x1b[4;0H--------------------------------");
    iprintf("\x1b[9;0H--------------------------------");
    iprintf("\x1b[12;0H--------------------------------");
    iprintf("\x1b[17;0H--------------------------------");

    uint32_t frame = 0;
    uint32_t last_keys = 0;
    float angle = 0.0f;

    while (pmMainLoop()) {
        scanKeys();
        uint32_t kDown = keysDown();
        if (kDown != 0u) {
            last_keys = kDown;
        }

        /* Safety timeout so a missed reply never permanently locks RTCom IPC */
        if (s_ipc_in_flight && (frame - s_ipc_sent_frm) > 90u) {
            s_ipc_in_flight = false;
        }

        if (kDown & KEY_A) {
            if (!s_ipc_in_flight) {
                s_ipc_in_flight = true;
                s_ipc_sent_frm = frame;
                if (!s_arm11_connected) {
                    pxiSend(PxiChannel_User0, BIFROST_IPC_UPLOAD_PLUGIN);
                } else {
                    pxiSend(PxiChannel_User0, BIFROST_IPC_PING_ARM11);
                }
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
            } else if (!s_ipc_in_flight) {
                uint32_t next_state = s_dmpgl_hook_on ? 0u : 1u;
                s_ipc_in_flight = true;
                s_ipc_sent_frm = frame;
                pxiSend(PxiChannel_User0, BIFROST_IPC_SET_DMPGL_HOOK | next_state);
            }
        }
        if (kDown & KEY_START) {
            stage_gate = (uint8_t)((stage_gate + 1u) & 3u);
        }
        if (kDown & KEY_SELECT) {
            if (s_arm11_connected && !s_ipc_in_flight) {
                uint8_t next_idx = s_peek_started
                    ? (uint8_t)((s_peek_idx + 1u) % BIFROST_PEEK_PRESET_COUNT)
                    : 0u;
                s_peek_started = true;
                s_ipc_in_flight = true;
                s_ipc_sent_frm = frame;
                s_peek_idx = next_idx;
                pxiSend(PxiChannel_User0, BIFROST_IPC_PEEK32 | next_idx);
            }
        }
        if (kDown & (KEY_L | KEY_R)) {
            widescreen_15_9 = !widescreen_15_9;
        }
        if (kDown & KEY_RIGHT) {
            scene_id = (BifrostDemoSceneId)(((int)scene_id + 1) % (int)BIFROST_SCENE_COUNT);
        }
        if (kDown & KEY_LEFT) {
            scene_id = (BifrostDemoSceneId)(((int)scene_id + (int)BIFROST_SCENE_COUNT - 1) % (int)BIFROST_SCENE_COUNT);
        }
        if (kDown & KEY_UP) {
            stress_mode = (uint8_t)((stress_mode + 1u) & 3u);
        }
        if (kDown & KEY_DOWN) {
            stress_mode = (uint8_t)((stress_mode + 3u) & 3u);
        }

        if (s_peek_auto_vram && s_arm11_connected && !s_ipc_in_flight) {
            s_peek_auto_vram = false;
            s_peek_started = true;
            s_ipc_in_flight = true;
            s_ipc_sent_frm = frame;
            s_peek_idx = BIFROST_PEEK_VRAM_HIT_ADDR;
            pxiSend(PxiChannel_User0, BIFROST_IPC_PEEK32 | BIFROST_PEEK_VRAM_HIT_ADDR);
        }

        size_t gx_words = bifrost_build_demo_scene(s_gxfifo_buf, 1024, scene_id, angle);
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
                (widescreen_15_9 ? BIFROST_FLAG_WIDESCREEN_15_9 : BIFROST_FLAG_PILLARBOX_4_3) |
                BIFROST_FLAG_DIAG_GATE_EN |
                ((uint16_t)(stage_gate & 3u) << BIFROST_FLAG_DIAG_GATE_SHIFT) |
                ((uint16_t)(stress_mode & 3u) << BIFROST_FLAG_STRESS_SHIFT);

            /* Encode into RAM staging buffer + flush cache BEFORE VBlank,
             * then DMA atomically into VRAM_A right at the start of VBlank. */
            uint8_t  pkt_type   = BIFROST_PKT_GXFIFO;
            const void *payload = s_gxfifo_buf;
            uint16_t pay_bytes  = gx_bytes;

            if (scene_id == BIFROST_SCENE_TEXTURED_GALLERY ||
                scene_id == BIFROST_SCENE_LIT_SHOWCASE) {
                size_t delta_len = bifrost_build_demo_tex_delta(s_tex_delta, sizeof(s_tex_delta));
                size_t boff = 0u;
                if (delta_len > 0u) {
                    boff = bifrost_bundle_append(
                        s_bundle_buf, sizeof(s_bundle_buf), boff,
                        BIFROST_PKT_TEX_DELTA, 0u,
                        s_tex_delta, (uint16_t)delta_len
                    );
                }
                if (boff > 0u || delta_len == 0u) {
                    boff = bifrost_bundle_append(
                        s_bundle_buf, sizeof(s_bundle_buf), boff,
                        BIFROST_PKT_GXFIFO, 0u,
                        s_gxfifo_buf, gx_bytes
                    );
                }
                if (boff > 0u) {
                    pkt_type  = BIFROST_PKT_BUNDLE;
                    payload   = s_bundle_buf;
                    pay_bytes = (uint16_t)boff;
                }
            }

            uint32_t total_px   = BIFROST_SYNC_PIXELS + (((16u + (uint32_t)pay_bytes) * 8u + 14u) / 15u);
            uint32_t copy_bytes = ((total_px * sizeof(uint16_t)) + 3u) & ~3u;
            if (copy_bytes > sizeof(s_vram_stage)) copy_bytes = sizeof(s_vram_stage);

            bifrost_encode_vram_frame(
                s_vram_stage,
                pkt_type,
                flags,
                frame,
                payload,
                pay_bytes
            );
            DC_FlushRange(s_vram_stage, copy_bytes);

            swiWaitForVBlank();
            /* Invalidate sync bar first, DMA payload+header, then publish 8-px sync bar LAST */
            ((volatile uint16_t *)VRAM_A)[0] = 0x0000u;
            if (copy_bytes > 16u) {
                dmaCopyWords(3, s_vram_stage + 8, (uint16_t *)VRAM_A + 8, copy_bytes - 16u);
            }
            dmaCopyWords(3, s_vram_stage, VRAM_A, 16u);
        }

        /* Auto-poll ARM11 telemetry round-robin every ~20 frames (3 words/sec) */
        if (s_arm11_connected && !s_ipc_in_flight && (frame % 20u == 2u)) {
            s_ipc_in_flight = true;
            s_ipc_sent_frm = frame;
            pxiSend(PxiChannel_User0, BIFROST_IPC_TELEM_POLL | k_telem_presets[s_telem_slot]);
        }

        frame++;

        /* Seed FPS/CRC baseline on first fresh swap/crc pair to avoid 140/0 oscillation */
        if (s_telem_pair_seq > 0u && !s_fps_seeded && s_telem_vals[0] > 0u) {
            s_prev_swap    = s_telem_vals[0];
            s_prev_crc     = s_telem_vals[1];
            s_prev_fps_frm = frame;
            s_last_fps_seq = s_telem_pair_seq;
            s_fps_seeded   = true;
        } else if (s_fps_seeded && s_telem_pair_seq != s_last_fps_seq) {
            uint32_t cur_swap = s_telem_vals[0];
            uint32_t cur_crc  = s_telem_vals[1];
            uint32_t dfrm     = frame - s_prev_fps_frm;
            uint32_t dswap    = cur_swap - s_prev_swap;
            uint32_t dcrc     = cur_crc - s_prev_crc;
            if (dfrm > 0u) {
                s_arm11_fps_x10 = (dswap * 600u) / dfrm;
            }
            if (dswap > 0u) {
                uint32_t pct = (dcrc * 100u) / dswap;
                s_arm11_crc_pct = (pct > 100u) ? 100u : pct;
            } else {
                s_arm11_crc_pct = 0u;
            }
            s_prev_swap    = cur_swap;
            s_prev_crc     = cur_crc;
            s_prev_fps_frm = frame;
            s_last_fps_seq = s_telem_pair_seq;
        }

        if ((frame % 15u) == 0u || kDown != 0u || s_connect_step > 0u) {
            if (top_mode == TOP_MODE_LOCAL_3D) {
                iprintf("\x1b[5;0HMode : LOCAL DS 3D (%s)", stage_gate_label(stage_gate));
            } else {
                iprintf("\x1b[5;0HMode : LGYFB1 [%s]     ", stage_gate_label(stage_gate));
            }
            iprintf("\x1b[6;0HRatio: %-7s Prb:%-10s",
                widescreen_15_9 ? "15:9" : "4:3",
                stress_mode_label(stress_mode));
            iprintf("\x1b[7;0HScene: %d/%d %-21s",
                (int)scene_id + 1, (int)BIFROST_SCENE_COUNT, bifrost_demo_scene_name(scene_id));
            iprintf("\x1b[8;0HGX   : %3uw (%4uB) F=%-9lu",
                (unsigned)gx_words, (unsigned)gx_bytes, (unsigned long)frame);

            if (s_arm11_connected) {
                iprintf("\x1b[10;0HRPC  :\x1b[32mON 0x%02X M%u #%-3u\x1b[39m          ",
                    (unsigned)s_last_ping_ack, (unsigned)s_rtc_mode, (unsigned)s_arm11_calls);
            } else if (s_connect_step > 0u) {
                iprintf("\x1b[10;0HRPC  :\x1b[33mSTEP %u/2 M%u r%02X\x1b[39m         ",
                    (unsigned)s_connect_step, (unsigned)s_rtc_mode, (unsigned)s_step_info);
            } else if (s_pxi_rx_cnt > 0u) {
                iprintf("\x1b[10;0HRPC  :\x1b[31mERR %u s%02X r%02X\x1b[39m          ",
                    s_rtcom_ok ? 1u : 0u, (unsigned)s_last_aux, (unsigned)s_last_res);
            } else {
                iprintf("\x1b[10;0HRPC  :\x1b[33mWAIT / press [A]\x1b[39m         ");
            }

            const char *sig_label = "OFF ";
            if (s_last_hook_rc == 0x3Au) {
                sig_label = "\x1b[32mN3DS\x1b[39m";
            } else if (s_last_hook_rc == 0x3Bu) {
                sig_label = "\x1b[32mO3DS\x1b[39m";
            } else if (s_last_hook_rc == 0xFEu) {
                sig_label = "\x1b[31mFAIL\x1b[39m";
            } else if (s_last_hook_rc == 0xAAu) {
                sig_label = "\x1b[33m[A]?\x1b[39m";
            }

            iprintf("\x1b[11;0HLGY  : S=%d T=%d B=%d %s r%02X    ",
                (s_probe_mask & BIFROST_PROBE_FOUND_SYNC)   ? 1 : 0,
                (s_probe_mask & BIFROST_PROBE_MORTON_TILED) ? 1 : 0,
                (s_probe_mask & BIFROST_PROBE_FOUND_MAGIC)  ? 1 : 0,
                sig_label, (unsigned)s_last_hook_rc);

            if (s_telem_has_data) {
                uint32_t fps_i = s_arm11_fps_x10 / 10u;
                uint32_t fps_f = s_arm11_fps_x10 % 10u;
                iprintf("\x1b[13;0HA11  : %2lu.%1lu fps  CRC:%3lu%%     ",
                    (unsigned long)fps_i, (unsigned long)fps_f,
                    (unsigned long)s_arm11_crc_pct);
                iprintf("\x1b[14;0HGeo  : %3lu tri  St=%-2ld (%s)   ",
                    (unsigned long)s_telem_vals[3],
                    (long)(int32_t)s_telem_vals[2],
                    bfr1_status_label(s_telem_vals[2]));
                iprintf("\x1b[15;0HPSC  :%-6lu P3D:%-10lu   ",
                    (unsigned long)s_telem_vals[4],
                    (unsigned long)s_telem_vals[5]);
                iprintf("\x1b[16;0HPPF  :%-6lu Swp:%-10lu   ",
                    (unsigned long)s_telem_vals[6],
                    (unsigned long)s_telem_vals[0]);
            } else {
                iprintf("\x1b[13;0HA11  : --.- fps  CRC:---%%     ");
                iprintf("\x1b[14;0HGeo  : --- tri  St=- (----)     ");
                iprintf("\x1b[15;0HPSC  :------ P3D:----------   ");
                iprintf("\x1b[16;0HPPF  :------ Swp:----------   ");
            }

            uint32_t peek_addr = k_peek_addrs[s_peek_idx];
            const char *peek_lbl = k_peek_labels[s_peek_idx];
            if (s_peek_has_val && s_peek_ok) {
                iprintf("\x1b[18;0H%s:%08lX=%08lX     ",
                    peek_lbl, (unsigned long)(peek_addr & ~3u), (unsigned long)s_peek_val);
            } else if (s_peek_has_val) {
                iprintf("\x1b[18;0H%s:\x1b[31mERR r%02lX @%08lX\x1b[39m   ",
                    peek_lbl, (unsigned long)s_peek_val, (unsigned long)(peek_addr & ~3u));
            } else {
                iprintf("\x1b[18;0H%s: %08lX [SEL]      ",
                    peek_lbl, (unsigned long)(peek_addr & ~3u));
            }

            iprintf("\x1b[19;0HPXI  : rx=%-5lu e=%u k=%04lX    ",
                (unsigned long)s_pxi_rx_cnt, (unsigned)s_last_evt, (unsigned long)last_keys);
        }
    }

    return 0;
}
