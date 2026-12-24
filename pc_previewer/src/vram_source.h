#ifndef BIFROST_VRAM_SOURCE_H
#define BIFROST_VRAM_SOURCE_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "bifrost_demo_scene.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BIFROST_VRAM_BYTE_SIZE (BIFROST_VRAM_PIXELS * sizeof(uint16_t)) /* 98,304 B */

typedef enum {
    BIFROST_SRC_DEMO = 0,
    BIFROST_SRC_FILE = 1,
    BIFROST_SRC_TCP  = 2
} BifrostVramSourceKind;

typedef struct {
    BifrostVramSourceKind kind;
    bool                  has_frame;
    uint16_t              last_vram[BIFROST_VRAM_PIXELS];
    uint32_t              tx_words[2048];
    uint8_t               tex_delta_buf[8192];
    uint8_t               bundle_buf[16384];
    uint32_t              tcp_frames_rx;
    char                  label[64];

    /* TCP server state (Phase 4 melonDS VRAM_A streaming) */
    intptr_t listen_sock;
    intptr_t client_sock;
    uint16_t tcp_port;
    bool     wsa_started;
    uint8_t  hdr_buf[4];
    size_t   hdr_got;
    uint32_t expected_len;
    uint8_t  payload_buf[BIFROST_VRAM_BYTE_SIZE];
    size_t   payload_got;
} BifrostVramSource;

void bifrost_src_init_demo(BifrostVramSource *src);
bool bifrost_src_init_file(BifrostVramSource *src, const char *path);
bool bifrost_src_init_tcp(BifrostVramSource *src, uint16_t port);
void bifrost_src_shutdown(BifrostVramSource *src);

/*
 * Acquires/updates a 256x192 RGB555 VRAM_A frame.
 * Returns true if `out_vram` holds a valid frame buffer.
 */
bool bifrost_src_get_frame(
    BifrostVramSource *src,
    BifrostDemoSceneId scene_id,
    float angle_deg,
    BifrostAspectMode aspect,
    uint32_t frame_id,
    uint16_t *out_vram,
    bool *out_updated
);

/*
 * Hardware-accurate 3DS LGYFB1 conversion:
 * RGB555 (bits [14:0]) -> 6-bit LCD -> 8-bit RGBA8 (0xRRGGBBFF LE) in 8x8 Morton Z-order.
 */
void bifrost_sim_vram_to_morton_rgba8(
    const uint16_t *vram_rgb555,
    uint32_t *out_morton_rgba8
);

#ifdef __cplusplus
}
#endif

#endif /* BIFROST_VRAM_SOURCE_H */
