/*
 * ctr_harness/source/main.c
 *
 * Standalone 3DS Native 400x240 Citro3D Replay & Verification Harness.
 * Exercises the EXACT same C99 `bifrost_protocol` + `bifrost_gxfifo` pipeline
 * that runs across the NDS -> TwlBg bridge:
 *   1. Generates genuine DS packed GXFIFO commands (or loads captured frames)
 *   2. Encodes them into a real 256x192 15-bit RGB555 VRAM_A buffer
 *   3. Decodes + CRC-verifies the VRAM_A buffer via bifrost_decode_vram_frame()
 *   4. Runs bifrost_gx_execute() to evaluate the DS matrix stack & triangulate
 *   5. Renders natively at 400x240 (true 15:9 widescreen) or 320x240 (4:3)
 *      on the DMP PICA200 GPU!
 */

#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <string.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "bifrost_demo_scene.h"
#include "vshader_shbin.h"

#define CLEAR_COLOR 0x0A0C14FFu

#define DISPLAY_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

#define MAX_VBO_VERTS 4096

typedef struct {
    float x, y, z;
    float r, g, b, a;
} PicaPosColorVert;

static PicaPosColorVert *s_vbo = NULL;
static DVLB_s           *s_vsh_dvlb = NULL;
static shaderProgram_s   s_program;
static int               s_uLoc_proj = -1;

static uint32_t          s_tx_gx_words[2048];
static uint32_t          s_rx_gx_words[2048];
static uint16_t          s_sim_vram_a[BIFROST_VRAM_PIXELS];
static BifrostTriVertex  s_decoded_tris[MAX_VBO_VERTS];
static BifrostGxState    s_gx_state;

/*
 * Converts standard OpenGL/DS clip-space Z ([-w, +w]) + landscape X/Y into
 * 3DS portrait tilt (240x400 LCD rotated 90 deg) and PICA200 Z ([-w, 0]).
 */
static void load_pica_tilted_projection(C3D_Mtx *out_mtx, const float gl_rows[4][4]) {
    /*
     * 3DS top screen physical scanout is 240 wide (X_pica) by 400 tall (Y_pica):
     *   x_pica = -y_gl
     *   y_pica = +x_gl
     *   z_pica = 0.5 * z_gl - 0.5 * w_gl  (maps [-w, +w] -> [-w, 0], reversed for GEQUAL or standard)
     * Note: Citro3D Mtx_PerspTilt uses GPU_GEQUAL with z in [-w, 0]: z_c3d = -0.5*(z_gl + w_gl) or +0.5*(z_gl - w_gl).
     * With standard OpenGL perspective (near -> z_gl = -w, far -> z_gl = +w) and C3D depth clear = 0,
     * GPU_GEQUAL expects near -> 0, far -> -w: z_pica = -0.5 * z_gl - 0.5 * w_gl!
     */
    for (int col = 0; col < 4; col++) {
        float rx = gl_rows[0][col];
        float ry = gl_rows[1][col];
        float rz = gl_rows[2][col];
        float rw = gl_rows[3][col];

        /* Note: C3D_Mtx row.x/y/z/w stores (w, z, y, x) in PICA uniform order! */
        out_mtx->r[0].c[3 - col] = -ry;
        out_mtx->r[1].c[3 - col] =  rx;
        out_mtx->r[2].c[3 - col] = -0.5f * rz - 0.5f * rw;
        out_mtx->r[3].c[3 - col] =  rw;
    }
}

static void init_pica_pipeline(void) {
    s_vsh_dvlb = DVLB_ParseFile((u32 *)vshader_shbin, vshader_shbin_size);
    shaderProgramInit(&s_program);
    shaderProgramSetVsh(&s_program, &s_vsh_dvlb->DVLE[0]);
    C3D_BindProgram(&s_program);

    s_uLoc_proj = shaderInstanceGetUniformLocation(s_program.vertexShader, "proj");

    C3D_AttrInfo *attrInfo = C3D_GetAttrInfo();
    AttrInfo_Init(attrInfo);
    AttrInfo_AddLoader(attrInfo, 0, GPU_FLOAT, 3);
    AttrInfo_AddLoader(attrInfo, 1, GPU_FLOAT, 4);

    s_vbo = (PicaPosColorVert *)linearAlloc(MAX_VBO_VERTS * sizeof(PicaPosColorVert));

    C3D_BufInfo *bufInfo = C3D_GetBufInfo();
    BufInfo_Init(bufInfo);
    BufInfo_Add(bufInfo, s_vbo, sizeof(PicaPosColorVert), 2, 0x10);

    C3D_TexEnv *env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);

    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);
}

int main(void) {
    gfxInitDefault();
    consoleInit(GFX_BOTTOM, NULL);
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);

    C3D_RenderTarget *target = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
    C3D_RenderTargetSetOutput(target, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);

    init_pica_pipeline();
    bifrost_gx_init(&s_gx_state);

    BifrostAspectMode aspect_mode = BIFROST_ASPECT_WIDESCREEN_400x240;
    float angle = 0.0f;
    uint32_t frame = 0;

    printf("\x1b[1;1H========================================");
    printf("\x1b[2;1H  PROJECT BIFROST - 3DS GXFIFO HARNESS  ");
    printf("\x1b[3;1H========================================");
    printf("\x1b[4;1HPipeline : GXFIFO -> 15b VRAM_A -> PICA");
    printf("\x1b[5;1H[A / L/R]: Toggle 400x240 vs 320x240 4:3");
    printf("\x1b[6;1H[START]  : Exit");

    while (aptMainLoop()) {
        hidScanInput();
        u32 kDown = hidKeysDown();
        if (kDown & KEY_START) break;
        if (kDown & (KEY_A | KEY_L | KEY_R)) {
            aspect_mode = (aspect_mode == BIFROST_ASPECT_WIDESCREEN_400x240)
                ? BIFROST_ASPECT_PILLARBOX_320x240
                : BIFROST_ASPECT_WIDESCREEN_400x240;
        }

        /* 1. Producer side: emit packed DS GXFIFO stream & pack into 15-bit VRAM_A */
        size_t tx_words = bifrost_build_demo_gxfifo_frame(s_tx_gx_words, 2048, angle);
        uint16_t flags = BIFROST_FLAG_FRAME_END |
            ((aspect_mode == BIFROST_ASPECT_WIDESCREEN_400x240)
                ? BIFROST_FLAG_WIDESCREEN_15_9
                : BIFROST_FLAG_PILLARBOX_4_3);

        bifrost_encode_vram_frame(
            s_sim_vram_a,
            BIFROST_PKT_GXFIFO,
            flags,
            frame,
            s_tx_gx_words,
            (uint16_t)(tx_words * sizeof(uint32_t))
        );

        /* 2. Consumer side: unpack 15-bit VRAM_A frame, verify CRC-16, execute GXFIFO */
        BifrostPacketHeader hdr;
        BifrostStatus st = bifrost_decode_vram_frame(s_sim_vram_a, &hdr, s_rx_gx_words, sizeof(s_rx_gx_words));
        size_t tri_verts = 0;

        if (st == BIFROST_OK && hdr.pkt_type == BIFROST_PKT_GXFIFO) {
            bifrost_gx_reset_frame(&s_gx_state);
            tri_verts = bifrost_gx_execute(
                &s_gx_state,
                s_rx_gx_words,
                hdr.payload_len / sizeof(uint32_t),
                s_decoded_tris,
                MAX_VBO_VERTS
            );
            for (size_t i = 0; i < tri_verts; i++) {
                s_vbo[i].x = s_decoded_tris[i].x;
                s_vbo[i].y = s_decoded_tris[i].y;
                s_vbo[i].z = s_decoded_tris[i].z;
                s_vbo[i].r = s_decoded_tris[i].r;
                s_vbo[i].g = s_decoded_tris[i].g;
                s_vbo[i].b = s_decoded_tris[i].b;
                s_vbo[i].a = s_decoded_tris[i].a;
            }
        }
        GSPGPU_FlushDataCache(s_vbo, tri_verts * sizeof(PicaPosColorVert));

        /* 3. Render on PICA200 at 400x240 widescreen or 320x240 4:3 pillarboxed */
        float proj_rows[4][4];
        C3D_Mtx pica_proj;
        bifrost_gx_get_pica_projection(&s_gx_state, aspect_mode, proj_rows);
        load_pica_tilted_projection(&pica_proj, proj_rows);

        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
            C3D_RenderTargetClear(target, C3D_CLEAR_ALL, CLEAR_COLOR, 0);
            C3D_FrameDrawOn(target);
            if (aspect_mode == BIFROST_ASPECT_PILLARBOX_320x240) {
                /* Portrait coordinates: height=400 -> center 320 leaves 40px top/bottom bars */
                C3D_SetViewport(0, 40, 240, 320);
            } else {
                C3D_SetViewport(0, 0, 240, 400);
            }
            C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_uLoc_proj, &pica_proj);
            if (tri_verts > 0) {
                C3D_DrawArrays(GPU_TRIANGLES, 0, (int)tri_verts);
            }
        C3D_FrameEnd(0);

        angle += 1.5f;
        if (angle >= 360.0f) angle -= 360.0f;
        frame++;

        if ((frame & 15u) == 0u) {
            printf("\x1b[8;1HDecode   : %s (CRC 0x%04X)  ",
                (st == BIFROST_OK) ? "BFR1 OK" : "ERR    ", (unsigned)hdr.payload_crc16);
            printf("\x1b[9;1HPacket   : %u B / %u B max  ",
                (unsigned)hdr.payload_len, (unsigned)BIFROST_MAX_FRAME_BYTES);
            printf("\x1b[10;1HTriangles: %u (%u verts)     ",
                (unsigned)(tri_verts / 3u), (unsigned)tri_verts);
            printf("\x1b[11;1HViewport : %-24s",
                (aspect_mode == BIFROST_ASPECT_WIDESCREEN_400x240)
                    ? "400x240 True 15:9 (0.8x)"
                    : "320x240 Exact 4:3");
        }
    }

    linearFree(s_vbo);
    shaderProgramFree(&s_program);
    DVLB_Free(s_vsh_dvlb);
    C3D_Fini();
    gfxExit();
    return 0;
}
