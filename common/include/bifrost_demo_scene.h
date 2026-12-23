#ifndef BIFROST_DEMO_SCENE_H
#define BIFROST_DEMO_SCENE_H

#include "bifrost_gxfifo.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Emits a genuine packed Nintendo DS GXFIFO command stream for Benchmark #1:
 *  - Sets 60-deg 4:3 DS perspective projection (256/192)
 *  - Central spinning 6-face RGBCMY cube (GX_PRIM_QUADS -> 12 triangles)
 *  - Orbiting hierarchical satellite octahedron/pyramid using MTX_PUSH/POP,
 *    MTX_TRANS, MTX_SCALE, and GX_PRIM_TRIANGLES (4 triangles)
 *  - Ends with GX_CMD_SWAP_BUFFERS
 *
 * The resulting uint32_t buffer can be:
 *  1) Written directly to NDS REG_GXFIFO (0x04000400) for local DS 3D preview
 *  2) Packed into VRAM_A (15-bit MODE_FB0) and decoded by bifrost_gx_execute()
 */
size_t bifrost_build_demo_gxfifo_frame(
    uint32_t *out_words,
    size_t max_words,
    float angle_deg
);

#ifdef __cplusplus
}
#endif

#endif /* BIFROST_DEMO_SCENE_H */
