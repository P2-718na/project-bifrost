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
#include "bifrost_texture.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BIFROST_PC_WIDTH         400
#define BIFROST_PC_HEIGHT        240
#define BIFROST_PC_MAX_VERTS     32768u
#define BIFROST_PC_MAX_BATCHES   2048u
#define BIFROST_PC_TEX_CACHE_LEN 256u

typedef struct {
    bool     used;
    GLuint   gl_tex;
    uint32_t teximage_param;
    uint32_t pltt_base;
    uint32_t tex_gen;
    uint32_t pltt_gen;
    uint32_t last_used_frame;
} BifrostGlTexSlot;

typedef struct {
    GLuint  screen_tex; /* 512x256 GL_RGB (stores 400x240 native frame) */
    GLuint  vram_tex;   /* 256x256 GL_RGB (stores 256x192 raw VRAM_A)   */
    uint8_t vram_rgb_scratch[BIFROST_VRAM_WIDTH * BIFROST_VRAM_HEIGHT * 3u];
    uint8_t capture_rgb[BIFROST_PC_WIDTH * BIFROST_PC_HEIGHT * 3u];

    /* Phase 3a DS texture cache (decoded RGBA8 -> GL_TEXTURE_2D) */
    BifrostGlTexSlot tex_cache[BIFROST_PC_TEX_CACHE_LEN];
    uint8_t         *tex_decode_rgba; /* 1024x1024x4 scratch, allocated in init */
    size_t           tex_decode_cap;
    uint32_t         cache_frame;
    uint32_t         cache_active_count;
    bool             has_gl12_clamp;
    bool             has_gl14_mirror;
    /*
     * Future Phase 3 extension points:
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
    const BifrostTexMemory *tex_mem,
    const BifrostDrawBatch *batches,
    size_t nbatches,
    BifrostAspectMode aspect,
    bool wireframe,
    bool enable_textures,
    bool linear_filter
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
