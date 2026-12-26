#include "bifrost_gl_renderer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_MIRRORED_REPEAT
#define GL_MIRRORED_REPEAT 0x8370
#endif

/* Matches Stage 4c hardware PICA200 clear color: 0x0C1224FF */
#define NAVY_R (12.0f / 255.0f)
#define NAVY_G (18.0f / 255.0f)
#define NAVY_B (36.0f / 255.0f)

static void init_nearest_rgb_tex(GLuint tex, GLsizei width, GLsizei height) {
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0, GL_RGB, GL_UNSIGNED_BYTE, NULL);
}

void bifrost_gl_init(BifrostGlRenderer *r) {
    if (!r) return;
    memset(r, 0, sizeof(*r));

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);

    glGenTextures(1, &r->screen_tex);
    init_nearest_rgb_tex(r->screen_tex, 512, 256);

    glGenTextures(1, &r->vram_tex);
    init_nearest_rgb_tex(r->vram_tex, 256, 256);

    /* Allocate max DS texture decode scratch (1024x1024 RGBA8 = 4 MB) */
    r->tex_decode_cap = 1024u * 1024u * 4u;
    r->tex_decode_rgba = (uint8_t *)malloc(r->tex_decode_cap);

    const char *ver = (const char *)glGetString(GL_VERSION);
    if (ver && ver[0] >= '0' && ver[0] <= '9') {
        int maj = ver[0] - '0';
        int min = (ver[1] == '.' && ver[2] >= '0' && ver[2] <= '9') ? (ver[2] - '0') : 0;
        r->has_gl12_clamp = (maj > 1) || (maj == 1 && min >= 2);
        r->has_gl14_mirror = (maj > 1) || (maj == 1 && min >= 4);
    }

    glBindTexture(GL_TEXTURE_2D, 0);
}

void bifrost_gl_shutdown(BifrostGlRenderer *r) {
    if (!r) return;
    for (size_t i = 0u; i < BIFROST_PC_TEX_CACHE_LEN; i++) {
        if (r->tex_cache[i].gl_tex != 0u) {
            glDeleteTextures(1, &r->tex_cache[i].gl_tex);
            r->tex_cache[i].gl_tex = 0u;
            r->tex_cache[i].used = false;
        }
    }
    if (r->tex_decode_rgba) {
        free(r->tex_decode_rgba);
        r->tex_decode_rgba = NULL;
        r->tex_decode_cap = 0u;
    }
    if (r->screen_tex != 0u) {
        glDeleteTextures(1, &r->screen_tex);
        r->screen_tex = 0u;
    }
    if (r->vram_tex != 0u) {
        glDeleteTextures(1, &r->vram_tex);
        r->vram_tex = 0u;
    }
}

static GLint choose_wrap_mode(const BifrostGlRenderer *r, bool repeat, bool flip) {
    if (repeat) {
        if (flip && r->has_gl14_mirror) {
            return GL_MIRRORED_REPEAT;
        }
        return GL_REPEAT;
    }
    return r->has_gl12_clamp ? GL_CLAMP_TO_EDGE : GL_CLAMP;
}

static GLuint lookup_or_upload_tex(
    BifrostGlRenderer *r,
    const BifrostTexMemory *tex_mem,
    uint32_t teximage_param,
    uint32_t pltt_base,
    bool linear_filter
) {
    if (!r || !tex_mem || !r->tex_decode_rgba) {
        return 0u;
    }

    BifrostTexInfo info;
    bifrost_tex_parse_param(teximage_param, &info);
    if (info.format == BIFROST_TEX_FMT_NONE) {
        return 0u;
    }

    /* 1. Exact cache hit (keyed by teximage_param + pltt_base + VRAM/pltt generation) */
    for (size_t i = 0u; i < BIFROST_PC_TEX_CACHE_LEN; i++) {
        BifrostGlTexSlot *s = &r->tex_cache[i];
        if (s->used &&
            s->teximage_param == teximage_param &&
            s->pltt_base      == pltt_base &&
            s->tex_gen        == tex_mem->tex_gen &&
            s->pltt_gen       == tex_mem->pltt_gen) {
            s->last_used_frame = r->cache_frame;
            glBindTexture(GL_TEXTURE_2D, s->gl_tex);
            GLint flt = linear_filter ? GL_LINEAR : GL_NEAREST;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, flt);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, flt);
            return s->gl_tex;
        }
    }

    /* 2. Decode DS texture into RGBA8 scratch */
    if (!bifrost_tex_decode_rgba8(
            tex_mem, teximage_param, pltt_base,
            r->tex_decode_rgba, r->tex_decode_cap)) {
        return 0u;
    }

    /* 3. Pick a free slot, stale same-param slot, or LRU slot */
    size_t victim = 0u;
    bool found = false;
    for (size_t i = 0u; i < BIFROST_PC_TEX_CACHE_LEN; i++) {
        if (!r->tex_cache[i].used) {
            victim = i;
            found = true;
            break;
        }
    }
    if (!found) {
        uint32_t oldest = r->tex_cache[0].last_used_frame;
        for (size_t i = 1u; i < BIFROST_PC_TEX_CACHE_LEN; i++) {
            if (r->tex_cache[i].last_used_frame < oldest) {
                oldest = r->tex_cache[i].last_used_frame;
                victim = i;
            }
        }
    }

    BifrostGlTexSlot *dst = &r->tex_cache[victim];
    if (!dst->used) {
        r->cache_active_count++;
    }
    if (dst->gl_tex == 0u) {
        glGenTextures(1, &dst->gl_tex);
    }

    dst->used            = true;
    dst->teximage_param  = teximage_param;
    dst->pltt_base       = pltt_base;
    dst->tex_gen         = tex_mem->tex_gen;
    dst->pltt_gen        = tex_mem->pltt_gen;
    dst->last_used_frame = r->cache_frame;

    glBindTexture(GL_TEXTURE_2D, dst->gl_tex);
    GLint flt = linear_filter ? GL_LINEAR : GL_NEAREST;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, flt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, flt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, choose_wrap_mode(r, info.repeat_s, info.flip_s));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, choose_wrap_mode(r, info.repeat_t, info.flip_t));
    glTexImage2D(
        GL_TEXTURE_2D, 0, GL_RGBA,
        (GLsizei)info.width, (GLsizei)info.height,
        0, GL_RGBA, GL_UNSIGNED_BYTE, r->tex_decode_rgba
    );

    return dst->gl_tex;
}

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
) {
    if (r) {
        r->cache_frame++;
    }

    glDisable(GL_TEXTURE_2D);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

    glViewport(0, 0, BIFROST_PC_WIDTH, BIFROST_PC_HEIGHT);
    glEnable(GL_SCISSOR_TEST);

    if (aspect == BIFROST_ASPECT_PILLARBOX_320x240) {
        /* Paint full 400x240 pure black for sidebars, then navy inside 320x240 */
        glScissor(0, 0, BIFROST_PC_WIDTH, BIFROST_PC_HEIGHT);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        glViewport(40, 0, 320, BIFROST_PC_HEIGHT);
        glScissor(40, 0, 320, BIFROST_PC_HEIGHT);
        glClearColor(NAVY_R, NAVY_G, NAVY_B, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    } else {
        glScissor(0, 0, BIFROST_PC_WIDTH, BIFROST_PC_HEIGHT);
        glClearColor(NAVY_R, NAVY_G, NAVY_B, 1.0f);
        glClearDepth(1.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }

    if (gx && tris && nverts >= 3u) {
        float proj_rows[4][4];
        GLfloat gl_proj[16];
        BifrostMtx4x4 active_proj;
        bool has_active_proj = false;

        glMatrixMode(GL_PROJECTION);
        if (!batches || nbatches == 0u) {
            bifrost_gx_build_pica_projection(&gx->proj_curr, aspect, proj_rows);
            for (int row = 0; row < 4; row++) {
                for (int col = 0; col < 4; col++) {
                    gl_proj[col * 4 + row] = proj_rows[row][col];
                }
            }
            glLoadMatrixf(gl_proj);
        }

        /* Vertices emitted by bifrost_gx_execute() are already in View Space */
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();

        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glDepthMask(GL_TRUE);
        glShadeModel(GL_SMOOTH);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

        if (wireframe) {
            glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        }

        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
        glVertexPointer(3, GL_FLOAT, (GLsizei)sizeof(BifrostTriVertex), &tris[0].x);
        glColorPointer(4, GL_UNSIGNED_BYTE, (GLsizei)sizeof(BifrostTriVertex), &tris[0].r);
        glTexCoordPointer(2, GL_FLOAT, (GLsizei)sizeof(BifrostTriVertex), &tris[0].u);

        if (batches && nbatches > 0u) {
            for (size_t b = 0u; b < nbatches; b++) {
                const BifrostDrawBatch *batch = &batches[b];
                if (batch->vert_count < 3u) {
                    continue;
                }

                if (!has_active_proj || memcmp(&active_proj, &batch->proj, sizeof(active_proj)) != 0) {
                    active_proj = batch->proj;
                    has_active_proj = true;
                    bifrost_gx_build_pica_projection(&batch->proj, aspect, proj_rows);
                    for (int row = 0; row < 4; row++) {
                        for (int col = 0; col < 4; col++) {
                            gl_proj[col * 4 + row] = proj_rows[row][col];
                        }
                    }
                    glMatrixMode(GL_PROJECTION);
                    glLoadMatrixf(gl_proj);
                    glMatrixMode(GL_MODELVIEW);
                }

                uint32_t attr = batch->polygon_attr;
                bool show_front = (attr & GX_POLYATTR_FRONT) != 0u;
                bool show_back  = (attr & GX_POLYATTR_BACK) != 0u;
                if (!show_front && !show_back) {
                    continue;
                }
                if (show_front && !show_back) {
                    glEnable(GL_CULL_FACE);
                    glFrontFace(GL_CCW);
                    glCullFace(GL_BACK);
                } else if (!show_front && show_back) {
                    glEnable(GL_CULL_FACE);
                    glFrontFace(GL_CCW);
                    glCullFace(GL_FRONT);
                } else {
                    glDisable(GL_CULL_FACE);
                }

                uint32_t alpha5 = (attr >> GX_POLYATTR_ALPHA_SHIFT) & 0x1Fu;
                bool poly_wire = wireframe || (alpha5 == 0u);
                bool translucent = (alpha5 >= 1u && alpha5 <= 30u);
                glPolygonMode(GL_FRONT_AND_BACK, poly_wire ? GL_LINE : GL_FILL);

                glDepthFunc((attr & GX_POLYATTR_DEPTH_EQUAL) ? GL_EQUAL : GL_LEQUAL);
                glDepthMask((translucent && !(attr & GX_POLYATTR_TRANS_DEPTH_WRITE)) ? GL_FALSE : GL_TRUE);

                uint32_t pmode = (attr >> GX_POLYATTR_MODE_SHIFT) & 3u;
                glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE,
                          (pmode == GX_POLYATTR_MODE_DECAL) ? GL_DECAL : GL_MODULATE);

                uint32_t fmt = (batch->teximage_param >> 26u) & 7u;
                GLuint gl_tex = 0u;
                if (enable_textures && !poly_wire && fmt != BIFROST_TEX_FMT_NONE && tex_mem) {
                    gl_tex = lookup_or_upload_tex(
                        r, tex_mem, batch->teximage_param, batch->pltt_base, linear_filter
                    );
                }

                if (gl_tex != 0u) {
                    glEnable(GL_TEXTURE_2D);
                    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
                    glEnable(GL_ALPHA_TEST);
                    glAlphaFunc(GL_GREATER, 0.0f);
                } else {
                    glDisable(GL_TEXTURE_2D);
                    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
                    glDisable(GL_ALPHA_TEST);
                }

                if (gl_tex != 0u || translucent) {
                    glEnable(GL_BLEND);
                    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                } else {
                    glDisable(GL_BLEND);
                }

                glDrawArrays(GL_TRIANGLES, (GLint)batch->first_vert, (GLsizei)batch->vert_count);
            }
        } else {
            glDrawArrays(GL_TRIANGLES, 0, (GLsizei)nverts);
        }

        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);
        glDepthMask(GL_TRUE);
        glDepthFunc(GL_LEQUAL);
        glDisable(GL_CULL_FACE);
        glDisable(GL_ALPHA_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    /* Phase 3c hook: orthographic 2D OAM/BG HUD composite pass */

    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glDisable(GL_SCISSOR_TEST);
}

void bifrost_gl_render_raw_vram(
    BifrostGlRenderer *r,
    const uint16_t *vram_256x192
) {
    if (!r || !vram_256x192) return;

    uint8_t *dst = r->vram_rgb_scratch;
    for (size_t i = 0; i < BIFROST_VRAM_PIXELS; i++) {
        uint16_t p = (uint16_t)(vram_256x192[i] & 0x7FFFu);
        uint32_t r5 = (uint32_t)(p & 0x1Fu);
        uint32_t g5 = (uint32_t)((p >> 5u) & 0x1Fu);
        uint32_t b5 = (uint32_t)((p >> 10u) & 0x1Fu);
        dst[i * 3u + 0u] = (uint8_t)((r5 << 3u) | (r5 >> 2u));
        dst[i * 3u + 1u] = (uint8_t)((g5 << 3u) | (g5 >> 2u));
        dst[i * 3u + 2u] = (uint8_t)((b5 << 3u) | (b5 >> 2u));
    }

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

    glViewport(0, 0, BIFROST_PC_WIDTH, BIFROST_PC_HEIGHT);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, (double)BIFROST_PC_WIDTH, 0.0, (double)BIFROST_PC_HEIGHT, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    glBindTexture(GL_TEXTURE_2D, r->vram_tex);
    glTexSubImage2D(
        GL_TEXTURE_2D, 0, 0, 0,
        (GLsizei)BIFROST_VRAM_WIDTH, (GLsizei)BIFROST_VRAM_HEIGHT,
        GL_RGB, GL_UNSIGNED_BYTE, r->vram_rgb_scratch
    );

    glEnable(GL_TEXTURE_2D);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);

    /*
     * Center 256x192 at 4:3 (320x240) inside 400x240.
     * Flip V so scanline 0 (8-pixel sync bar) renders at the top edge.
     */
    const float u_max = (float)BIFROST_VRAM_WIDTH / 256.0f;
    const float v_max = (float)BIFROST_VRAM_HEIGHT / 256.0f;
    const float x0 = 40.0f;
    const float x1 = 360.0f;
    const float y0 = 0.0f;
    const float y1 = 240.0f;

    glBegin(GL_QUADS);
        glTexCoord2f(0.0f,  v_max); glVertex2f(x0, y0);
        glTexCoord2f(u_max, v_max); glVertex2f(x1, y0);
        glTexCoord2f(u_max, 0.0f);  glVertex2f(x1, y1);
        glTexCoord2f(0.0f,  0.0f);  glVertex2f(x0, y1);
    glEnd();

    glDisable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, 0);
}

bool bifrost_gl_write_ppm(
    const char *path,
    const uint8_t *rgb_bottom_up,
    int width,
    int height
) {
    if (!path || !rgb_bottom_up || width <= 0 || height <= 0) {
        return false;
    }
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        return false;
    }
    fprintf(fp, "P6\n%d %d\n255\n", width, height);
    size_t row_bytes = (size_t)width * 3u;
    for (int y = height - 1; y >= 0; y--) {
        if (fwrite(rgb_bottom_up + ((size_t)y * row_bytes), 1, row_bytes, fp) != row_bytes) {
            fclose(fp);
            return false;
        }
    }
    fclose(fp);
    return true;
}

void bifrost_gl_present(
    BifrostGlRenderer *r,
    int win_w,
    int win_h,
    const char *dump_ppm_path
) {
    if (!r) return;

    if (dump_ppm_path != NULL) {
        glReadBuffer(GL_BACK);
        glFinish();
        glReadPixels(
            0, 0, BIFROST_PC_WIDTH, BIFROST_PC_HEIGHT,
            GL_RGB, GL_UNSIGNED_BYTE, r->capture_rgb
        );
        bifrost_gl_write_ppm(
            dump_ppm_path, r->capture_rgb, BIFROST_PC_WIDTH, BIFROST_PC_HEIGHT
        );
    }

    if (win_w == BIFROST_PC_WIDTH && win_h == BIFROST_PC_HEIGHT) {
        return;
    }
    if (win_w < 1 || win_h < 1) {
        return;
    }

    glBindTexture(GL_TEXTURE_2D, r->screen_tex);
    glCopyTexSubImage2D(
        GL_TEXTURE_2D, 0, 0, 0, 0, 0,
        BIFROST_PC_WIDTH, BIFROST_PC_HEIGHT
    );

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);

    glViewport(0, 0, win_w, win_h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    /* Aspect-preserving centered 400:240 destination quad */
    float scale_x = (float)win_w / (float)BIFROST_PC_WIDTH;
    float scale_y = (float)win_h / (float)BIFROST_PC_HEIGHT;
    float scale = (scale_x < scale_y) ? scale_x : scale_y;
    float dw = (float)BIFROST_PC_WIDTH * scale;
    float dh = (float)BIFROST_PC_HEIGHT * scale;
    float dx = ((float)win_w - dw) * 0.5f;
    float dy = ((float)win_h - dh) * 0.5f;

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0.0, (double)win_w, 0.0, (double)win_h, -1.0, 1.0);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();

    const float u_max = (float)BIFROST_PC_WIDTH / 512.0f;
    const float v_max = (float)BIFROST_PC_HEIGHT / 256.0f;

    glEnable(GL_TEXTURE_2D);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
    glBegin(GL_QUADS);
        glTexCoord2f(0.0f,  0.0f);  glVertex2f(dx,      dy);
        glTexCoord2f(u_max, 0.0f);  glVertex2f(dx + dw, dy);
        glTexCoord2f(u_max, v_max); glVertex2f(dx + dw, dy + dh);
        glTexCoord2f(0.0f,  v_max); glVertex2f(dx,      dy + dh);
    glEnd();
    glDisable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, 0);
}
