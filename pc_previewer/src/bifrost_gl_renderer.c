#include "bifrost_gl_renderer.h"
#include <stdio.h>
#include <string.h>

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

    glBindTexture(GL_TEXTURE_2D, 0);
}

void bifrost_gl_shutdown(BifrostGlRenderer *r) {
    if (!r) return;
    if (r->screen_tex != 0u) {
        glDeleteTextures(1, &r->screen_tex);
        r->screen_tex = 0u;
    }
    if (r->vram_tex != 0u) {
        glDeleteTextures(1, &r->vram_tex);
        r->vram_tex = 0u;
    }
}

void bifrost_gl_render_3d(
    BifrostGlRenderer *r,
    const BifrostGxState *gx,
    const BifrostTriVertex *tris,
    size_t nverts,
    BifrostAspectMode aspect,
    bool wireframe
) {
    (void)r;

    glDisable(GL_TEXTURE_2D);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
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
        bifrost_gx_get_pica_projection(gx, aspect, proj_rows);

        /* Convert row-major dp4 matrix -> OpenGL column-major matrix */
        GLfloat gl_proj[16];
        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 4; col++) {
                gl_proj[col * 4 + row] = proj_rows[row][col];
            }
        }

        glMatrixMode(GL_PROJECTION);
        glLoadMatrixf(gl_proj);

        /* Vertices emitted by bifrost_gx_execute() are already in View Space */
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();

        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glDepthMask(GL_TRUE);
        glShadeModel(GL_SMOOTH);

        if (wireframe) {
            glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        }

        /*
         * Phase 3a hook: bind decoded GL_TEXTURE_2D and TexCoordArray here.
         * Phase 3b hook: apply POLYGON_ATTR culling, alpha, and fog state.
         */
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
        glVertexPointer(3, GL_FLOAT, (GLsizei)sizeof(BifrostTriVertex), &tris[0].x);
        glColorPointer(4, GL_FLOAT, (GLsizei)sizeof(BifrostTriVertex), &tris[0].r);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)nverts);
        glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);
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
