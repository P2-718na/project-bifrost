#ifndef BIFROST_DEMO_SCENE_H
#define BIFROST_DEMO_SCENE_H

#include "bifrost_gxfifo.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BIFROST_SCENE_CUBE_PYRAMID     = 0,
    BIFROST_SCENE_STRESS_GRID      = 1,
    BIFROST_SCENE_ASPECT_FRAMING   = 2,
    BIFROST_SCENE_TEXTURED_GALLERY = 3,
    BIFROST_SCENE_LIT_SHOWCASE     = 4,
    BIFROST_SCENE_COUNT            = 5
} BifrostDemoSceneId;

/* Returns a short UI label (<= 16 chars) for the given demo scene ID. */
const char *bifrost_demo_scene_name(BifrostDemoSceneId scene_id);

/*
 * Emits a genuine packed Nintendo DS GXFIFO command stream for the selected
 * test scene, ending with GX_CMD_SWAP_BUFFERS.
 *
 * The resulting uint32_t buffer can be:
 *  1) Written directly to NDS REG_GXFIFO (0x04000400) for local DS 3D preview
 *  2) Packed into VRAM_A (15-bit MODE_FB0) and decoded by bifrost_gx_execute()
 */
size_t bifrost_build_demo_scene(
    uint32_t *out_words,
    size_t max_words,
    BifrostDemoSceneId scene_id,
    float angle_deg
);

/*
 * Builds a BIFROST_PKT_TEX_DELTA (0x02) payload containing 7 compact 16x16
 * procedural DS textures exercising every active DS hardware texture format:
 *   4bpp, 4x4 compressed (modes 0..3), A3I5, A5I3, 2bpp (<<3 pltt), DIRECT16, 8bpp.
 * Returns total bytes written, or 0 if max_bytes is too small.
 */
size_t bifrost_build_demo_tex_delta(uint8_t *out_delta, size_t max_bytes);

/* Backwards-compatible wrapper for BIFROST_SCENE_CUBE_PYRAMID. */
size_t bifrost_build_demo_gxfifo_frame(
    uint32_t *out_words,
    size_t max_words,
    float angle_deg
);

#ifdef __cplusplus
}
#endif

#endif /* BIFROST_DEMO_SCENE_H */
