#ifndef BIFROST_GL_RENDERER_H
#define BIFROST_GL_RENDERER_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include <GL/gl.h>

#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BIFROST_PC_WIDTH     400
#define BIFROST_PC_HEIGHT    240
#define BIFROST_PC_MAX_VERTS 16384u

typedef struct {
    GLuint  screen_tex; /* 512x256 GL_RGB (stores 400x240 native frame) */
    GLuint  vram_tex;   /* 256x256 GL_RGB (stores 256x192 raw VRAM_A)   */
    uint8_t vram_rgb_scratch[BIFROST_VRAM_WIDTH * BIFROST_VRAM_HEIGHT * 3u];
    uint8_t capture_rgb[BIFROST_PC_WIDTH * BIFROST_PC_HEIGHT * 3u];
    /*
     * Future Phase 3 extension points:
     *   - Phase 3a (Textures): GLuint tex_cache[...] for BIFROST_PKT_TEX_DELTA
     *   - Phase 3b (Lighting): POLYGON_ATTR culling, alpha blending, and fog
     *   - Phase 3c (2D HUD):   Ortho pass compositing BIFROST_PKT_OAM_HUD
     */
} BifrostGlRenderer;

void bifrost_gl_init(BifrostGlRenderer *r);
void bifrost_gl_shutdown(BifrostGlRenderer *r);

void bifrost_gl_render_3d(
    BifrostGlRenderer *r,
    const BifrostGxState *gx,
    const BifrostTriVertex *tris,
    size_t nverts,
    BifrostAspectMode aspect,
    bool wireframe
);

void bifrost_gl_render_raw_vram(
    BifrostGlRenderer *r,
    const uint16_t *vram_256x192
);

void bifrost_gl_present(
    BifrostGlRenderer *r,
    int win_w,
    int win_h,
    const char *dump_ppm_path
);

bool bifrost_gl_write_ppm(
    const char *path,
    const uint8_t *rgb_bottom_up,
    int width,
    int height
);

#ifdef __cplusplus
}
#endif

#endif /* BIFROST_GL_RENDERER_H */
