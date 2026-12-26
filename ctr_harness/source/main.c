/*
 * ctr_harness/source/main.c
 *
 * Standalone 3DS Native 400x240 Citro3D Replay & Verification Harness.
 * Exercises the EXACT same C99 `bifrost_protocol` + `bifrost_texture` +
 * `bifrost_gxfifo` pipeline that runs across the NDS -> TwlBg bridge:
 *   1. Generates genuine DS packed GXFIFO commands (+ TEX_DELTA bundles)
 *   2. Encodes them into a real 256x192 15-bit RGB555 VRAM_A buffer
 *   3. Decodes + CRC-verifies the VRAM_A buffer via bifrost_decode_vram_frame()
 *   4. Applies TEX_DELTA, decodes & Morton-swizzles textures via bifrost_tex_*
 *   5. Executes bifrost_gx_execute_batched() & renders natively at 400x240
 *      (15:9 widescreen) or 320x240 (4:3) on the DMP PICA200 GPU!
 */

#include <3ds.h>
#include <citro3d.h>
#include <stdio.h>
#include <string.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "bifrost_texture.h"
#include "bifrost_demo_scene.h"
#include "vshader_shbin.h"

#define CLEAR_COLOR 0x0C1224FFu

#define DISPLAY_TRANSFER_FLAGS \
    (GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | \
     GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
     GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

#define MAX_VBO_VERTS   4096u
#define MAX_BATCHES     128u
#define TEX_CACHE_SLOTS 32u

typedef struct {
    C3D_Tex  tex;
    uint32_t teximage_param;
    uint32_t pltt_base;
    uint32_t tex_gen;
    uint32_t pltt_gen;
    bool     used;
} HarnessTexSlot;

static BifrostTriVertex *s_vbo = NULL;
static DVLB_s           *s_vsh_dvlb = NULL;
static shaderProgram_s   s_program;
static int               s_uLoc_proj = -1;

static uint32_t          s_tx_gx_words[2048];
static uint8_t           s_tx_tex_delta[4096];
static uint8_t           s_tx_bundle[6144];
static uint8_t           s_rx_payload[6144];
static uint32_t          s_rx_gx_words[2048];
static uint16_t          s_sim_vram_a[BIFROST_VRAM_PIXELS];
static BifrostDrawBatch  s_batches[MAX_BATCHES];
static BifrostGxState    s_gx_state;
static BifrostTexMemory  s_tex_mem;
static uint8_t           s_tex_decode_rgba[256u * 256u * 4u];
static HarnessTexSlot    s_tex_cache[TEX_CACHE_SLOTS];
static uint32_t          s_tex_cache_cnt = 0u;
static uint32_t          s_tex_evict_idx = 0u;

/*
 * Converts standard OpenGL/DS clip-space Z ([-w, +w]) + landscape X/Y into
 * 3DS portrait tilt (240x400 LCD rotated 90 deg) and PICA200 Z ([-w, 0]).
 */
static void load_pica_tilted_projection(C3D_Mtx *out_mtx, const float gl_rows[4][4]) {
    for (int col = 0; col < 4; col++) {
        float rx = gl_rows[0][col];
        float ry = gl_rows[1][col];
        float rz = gl_rows[2][col];
        float rw = gl_rows[3][col];

        /* C3D_Mtx row.x/y/z/w stores (w, z, y, x) in PICA uniform order.
         * With DEPTHMAP_SCALE = -1, DEPTHMAP_OFFSET = 0, and GPU_GEQUAL,
         * +0.5*rz - 0.5*rw maps Near (-rw) -> depth 1.0 and Far (+rw) -> depth 0.0. */
        out_mtx->r[0].c[3 - col] =  ry;
        out_mtx->r[1].c[3 - col] = -rx;
        out_mtx->r[2].c[3 - col] =  0.5f * rz - 0.5f * rw;
        out_mtx->r[3].c[3 - col] =  rw;
    }
}

static GPU_TEXTURE_WRAP_PARAM pica_wrap_mode(bool repeat, bool flip) {
    if (!repeat) return GPU_CLAMP_TO_EDGE;
    return flip ? GPU_MIRRORED_REPEAT : GPU_REPEAT;
}

static int tex_cache_lookup_or_upload(uint32_t teximage_param, uint32_t pltt_base) {
    BifrostTexInfo info;
    bifrost_tex_parse_param(teximage_param, &info);
    if (info.format == BIFROST_TEX_FMT_NONE) {
        return -1;
    }

    for (uint32_t i = 0u; i < TEX_CACHE_SLOTS; i++) {
        const HarnessTexSlot *s = &s_tex_cache[i];
        if (s->used &&
            s->teximage_param == teximage_param &&
            s->pltt_base      == pltt_base &&
            s->tex_gen        == s_tex_mem.tex_gen &&
            s->pltt_gen       == s_tex_mem.pltt_gen) {
            return (int)i;
        }
    }

    uint32_t pixels = (uint32_t)info.width * (uint32_t)info.height;
    if (pixels == 0u || pixels > (sizeof(s_tex_decode_rgba) / 4u) ||
        info.width < 8u || info.height < 8u) {
        return -1;
    }

    if (!bifrost_tex_decode_rgba8(
            &s_tex_mem, teximage_param, pltt_base,
            s_tex_decode_rgba, sizeof(s_tex_decode_rgba))) {
        return -1;
    }

    int slot_idx = -1;
    for (uint32_t i = 0u; i < TEX_CACHE_SLOTS; i++) {
        if (!s_tex_cache[i].used) {
            slot_idx = (int)i;
            break;
        }
    }
    if (slot_idx < 0) {
        slot_idx = (int)(s_tex_evict_idx % TEX_CACHE_SLOTS);
        s_tex_evict_idx++;
        if (s_tex_cache[slot_idx].used) {
            C3D_TexDelete(&s_tex_cache[slot_idx].tex);
            s_tex_cache[slot_idx].used = false;
            if (s_tex_cache_cnt > 0u) s_tex_cache_cnt--;
        }
    }

    HarnessTexSlot *dst = &s_tex_cache[slot_idx];
    bool use_rgba4 = (info.format == BIFROST_TEX_FMT_A3I5 || info.format == BIFROST_TEX_FMT_A5I3);
    if (!C3D_TexInit(&dst->tex, (u16)info.width, (u16)info.height,
                     use_rgba4 ? GPU_RGBA4 : GPU_RGBA5551)) {
        return -1;
    }

    if (!bifrost_tex_swizzle_pica16(
            s_tex_decode_rgba,
            info.width, info.height,
            use_rgba4,
            (uint16_t *)dst->tex.data)) {
        C3D_TexDelete(&dst->tex);
        return -1;
    }

    GSPGPU_FlushDataCache(dst->tex.data, pixels * 2u);
    C3D_TexSetWrap(&dst->tex,
        pica_wrap_mode(info.repeat_s, info.flip_s),
        pica_wrap_mode(info.repeat_t, info.flip_t));
    C3D_TexSetFilter(&dst->tex, GPU_NEAREST, GPU_NEAREST);

    dst->teximage_param = teximage_param;
    dst->pltt_base      = pltt_base;
    dst->tex_gen        = s_tex_mem.tex_gen;
    dst->pltt_gen       = s_tex_mem.pltt_gen;
    dst->used           = true;
    s_tex_cache_cnt++;
    return slot_idx;
}

static void tex_cache_clear_all(void) {
    for (uint32_t i = 0u; i < TEX_CACHE_SLOTS; i++) {
        if (s_tex_cache[i].used) {
            C3D_TexDelete(&s_tex_cache[i].tex);
            s_tex_cache[i].used = false;
        }
    }
    s_tex_cache_cnt = 0u;
    s_tex_evict_idx = 0u;
}

static void process_incoming_packet(uint8_t pkt_type, const uint8_t *payload, size_t len,
                                    size_t *out_gx_bytes) {
    if (pkt_type == BIFROST_PKT_TEX_DELTA) {
        bifrost_tex_apply_delta(&s_tex_mem, payload, len);
        return;
    }
    if (pkt_type == BIFROST_PKT_GXFIFO && len >= 4u && len <= sizeof(s_rx_gx_words)) {
        memcpy(s_rx_gx_words, payload, len);
        *out_gx_bytes = len;
        return;
    }
    if (pkt_type == BIFROST_PKT_BUNDLE) {
        size_t cursor = 0u;
        BifrostSubPacketHeader sub;
        const uint8_t *sub_data = NULL;
        while (bifrost_bundle_next(payload, len, &cursor, &sub, &sub_data)) {
            if (sub.pkt_type != BIFROST_PKT_BUNDLE) {
                process_incoming_packet(sub.pkt_type, sub_data, sub.len, out_gx_bytes);
            }
        }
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
    AttrInfo_AddLoader(attrInfo, 1, GPU_UNSIGNED_BYTE, 4);
    AttrInfo_AddLoader(attrInfo, 2, GPU_FLOAT, 2);

    s_vbo = (BifrostTriVertex *)linearAlloc(MAX_VBO_VERTS * sizeof(BifrostTriVertex));

    C3D_BufInfo *bufInfo = C3D_GetBufInfo();
    BufInfo_Init(bufInfo);
    BufInfo_Add(bufInfo, s_vbo, sizeof(BifrostTriVertex), 3, 0x210);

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
    bifrost_tex_mem_init(&s_tex_mem);

    BifrostAspectMode aspect_mode = BIFROST_ASPECT_WIDESCREEN_400x240;
    BifrostDemoSceneId scene_id = BIFROST_SCENE_TEXTURED_GALLERY;
    float angle = 0.0f;
    uint32_t frame = 0;

    printf("\x1b[1;1H========================================");
    printf("\x1b[2;1H  PROJECT BIFROST - 3DS GXFIFO HARNESS  ");
    printf("\x1b[3;1H========================================");
    printf("\x1b[4;1HPipeline : GXFIFO -> 15b VRAM_A -> PICA");
    printf("\x1b[5;1H[A/L/R]  : Toggle 400x240 vs 320x240 4:3");
    printf("\x1b[6;1H[</>]    : Cycle Scenes  [START]: Exit");

    while (aptMainLoop()) {
        hidScanInput();
        u32 kDown = hidKeysDown();
        if (kDown & KEY_START) break;
        if (kDown & (KEY_A | KEY_L | KEY_R)) {
            aspect_mode = (aspect_mode == BIFROST_ASPECT_WIDESCREEN_400x240)
                ? BIFROST_ASPECT_PILLARBOX_320x240
                : BIFROST_ASPECT_WIDESCREEN_400x240;
        }
        if (kDown & KEY_RIGHT) {
            scene_id = (BifrostDemoSceneId)(((int)scene_id + 1) % (int)BIFROST_SCENE_COUNT);
        }
        if (kDown & KEY_LEFT) {
            scene_id = (BifrostDemoSceneId)(((int)scene_id + (int)BIFROST_SCENE_COUNT - 1) % (int)BIFROST_SCENE_COUNT);
        }

        /* 1. Producer side: emit packed DS GXFIFO (+ TEX_DELTA bundle for Scenes 3 & 4) */
        size_t tx_words = bifrost_build_demo_scene(s_tx_gx_words, 2048, scene_id, angle);
        uint16_t gx_bytes = (uint16_t)(tx_words * sizeof(uint32_t));
        uint8_t pkt_type = BIFROST_PKT_GXFIFO;
        const void *tx_payload = s_tx_gx_words;
        uint16_t tx_bytes = gx_bytes;

        if (scene_id == BIFROST_SCENE_TEXTURED_GALLERY ||
            scene_id == BIFROST_SCENE_LIT_SHOWCASE) {
            size_t delta_len = bifrost_build_demo_tex_delta(s_tx_tex_delta, sizeof(s_tx_tex_delta));
            size_t boff = 0u;
            if (delta_len > 0u) {
                boff = bifrost_bundle_append(
                    s_tx_bundle, sizeof(s_tx_bundle), boff,
                    BIFROST_PKT_TEX_DELTA, 0u,
                    s_tx_tex_delta, (uint16_t)delta_len
                );
            }
            boff = bifrost_bundle_append(
                s_tx_bundle, sizeof(s_tx_bundle), boff,
                BIFROST_PKT_GXFIFO, 0u,
                s_tx_gx_words, gx_bytes
            );
            if (boff > 0u) {
                pkt_type   = BIFROST_PKT_BUNDLE;
                tx_payload = s_tx_bundle;
                tx_bytes   = (uint16_t)boff;
            }
        }

        uint16_t flags = BIFROST_FLAG_FRAME_END |
            ((aspect_mode == BIFROST_ASPECT_WIDESCREEN_400x240)
                ? BIFROST_FLAG_WIDESCREEN_15_9
                : BIFROST_FLAG_PILLARBOX_4_3);

        bifrost_encode_vram_frame(
            s_sim_vram_a,
            pkt_type,
            flags,
            frame,
            tx_payload,
            tx_bytes
        );

        /* 2. Consumer side: unpack 15-bit VRAM_A frame, verify CRC-16, execute GXFIFO */
        BifrostPacketHeader hdr;
        BifrostStatus st = bifrost_decode_vram_frame(
            s_sim_vram_a, &hdr, s_rx_payload, sizeof(s_rx_payload)
        );
        size_t rx_gx_bytes = 0u;
        size_t tri_verts = 0u;
        size_t nbatches = 0u;

        if (st == BIFROST_OK) {
            process_incoming_packet(hdr.pkt_type, s_rx_payload, hdr.payload_len, &rx_gx_bytes);
            if (rx_gx_bytes >= 4u) {
                bifrost_gx_reset_frame(&s_gx_state);
                tri_verts = bifrost_gx_execute_batched(
                    &s_gx_state,
                    s_rx_gx_words,
                    rx_gx_bytes / sizeof(uint32_t),
                    s_vbo,
                    MAX_VBO_VERTS,
                    s_batches,
                    MAX_BATCHES,
                    &nbatches
                );
            }
        }
        if (tri_verts > 0u) {
            GSPGPU_FlushDataCache(s_vbo, tri_verts * sizeof(BifrostTriVertex));
        }

        /* 3. Render on PICA200 at 400x240 widescreen or 320x240 4:3 pillarboxed */
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
            C3D_RenderTargetClear(target, C3D_CLEAR_ALL, CLEAR_COLOR, 0);
            C3D_FrameDrawOn(target);
            if (aspect_mode == BIFROST_ASPECT_PILLARBOX_320x240) {
                C3D_SetViewport(0, 40, 240, 320);
            } else {
                C3D_SetViewport(0, 0, 240, 400);
            }

            BifrostMtx4x4 active_proj;
            bool has_proj = false;
            C3D_TexEnv *env = C3D_GetTexEnv(0);

            for (size_t b = 0u; b < nbatches; b++) {
                const BifrostDrawBatch *batch = &s_batches[b];
                if (batch->vert_count < 3u) continue;

                uint32_t attr = batch->polygon_attr;
                bool show_front = (attr & GX_POLYATTR_FRONT) != 0u;
                bool show_back  = (attr & GX_POLYATTR_BACK) != 0u;
                if (!show_front && !show_back) continue;

                if (!has_proj || memcmp(&active_proj, &batch->proj, sizeof(active_proj)) != 0) {
                    active_proj = batch->proj;
                    has_proj = true;
                    float proj_rows[4][4];
                    C3D_Mtx pica_proj;
                    bifrost_gx_build_pica_projection(&batch->proj, aspect_mode, proj_rows);
                    load_pica_tilted_projection(&pica_proj, proj_rows);
                    C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_uLoc_proj, &pica_proj);
                }

                GPU_CULLMODE cull = (show_front && show_back)
                    ? GPU_CULL_NONE
                    : (show_front ? GPU_CULL_BACK_CCW : GPU_CULL_FRONT_CCW);
                C3D_CullFace(cull);

                uint32_t alpha5 = (attr >> GX_POLYATTR_ALPHA_SHIFT) & 0x1Fu;
                bool translucent = (alpha5 >= 1u && alpha5 <= 30u);
                bool depth_eq = (attr & GX_POLYATTR_DEPTH_EQUAL) != 0u;
                bool depth_wr = !(translucent && !(attr & GX_POLYATTR_TRANS_DEPTH_WRITE));
                C3D_DepthTest(true, depth_eq ? GPU_EQUAL : GPU_GEQUAL,
                              depth_wr ? GPU_WRITE_ALL : GPU_WRITE_COLOR);

                uint32_t fmt = (batch->teximage_param >> 26u) & 7u;
                int slot = -1;
                if (fmt != BIFROST_TEX_FMT_NONE && alpha5 != 0u) {
                    slot = tex_cache_lookup_or_upload(batch->teximage_param, batch->pltt_base);
                }

                C3D_TexEnvInit(env);
                if (slot >= 0) {
                    C3D_TexBind(0, &s_tex_cache[slot].tex);
                    C3D_AlphaTest(true, GPU_GREATER, 0);
                    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                                   GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                                   GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
                    uint32_t pmode = (attr >> GX_POLYATTR_MODE_SHIFT) & 3u;
                    if (pmode == GX_POLYATTR_MODE_DECAL) {
                        C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_TEXTURE0);
                        C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_COLOR, GPU_TEVOP_RGB_SRC_ALPHA);
                        C3D_TexEnvFunc(env, C3D_RGB, GPU_INTERPOLATE);
                        C3D_TexEnvSrc(env, C3D_Alpha, GPU_PRIMARY_COLOR, 0, 0);
                        C3D_TexEnvFunc(env, C3D_Alpha, GPU_REPLACE);
                    } else {
                        C3D_TexEnvSrc(env, C3D_Both, GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
                        C3D_TexEnvFunc(env, C3D_Both, GPU_MODULATE);
                    }
                } else {
                    C3D_AlphaTest(false, GPU_ALWAYS, 0);
                    if (translucent) {
                        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                                       GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
                                       GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
                    } else {
                        C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                                       GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
                    }
                    C3D_TexEnvSrc(env, C3D_Both, GPU_PRIMARY_COLOR, 0, 0);
                    C3D_TexEnvFunc(env, C3D_Both, GPU_REPLACE);
                }

                C3D_DrawArrays(GPU_TRIANGLES, (int)batch->first_vert, (int)batch->vert_count);
            }
        C3D_FrameEnd(0);

        angle += 1.5f;
        if (angle >= 360.0f) angle -= 360.0f;
        frame++;

        if ((frame & 15u) == 0u || kDown != 0u) {
            printf("\x1b[8;1HScene    : %d/%d %-22s",
                (int)scene_id + 1, (int)BIFROST_SCENE_COUNT, bifrost_demo_scene_name(scene_id));
            printf("\x1b[9;1HDecode   : %s (CRC 0x%04X)  ",
                (st == BIFROST_OK) ? "BFR1 OK" : "ERR    ", (unsigned)hdr.payload_crc16);
            printf("\x1b[10;1HPacket   : %u B / %u B max  ",
                (unsigned)hdr.payload_len, (unsigned)BIFROST_MAX_FRAME_BYTES);
            printf("\x1b[11;1HGeo      : %u tri  %u batch  %u tex   ",
                (unsigned)(tri_verts / 3u), (unsigned)nbatches, (unsigned)s_tex_cache_cnt);
            printf("\x1b[12;1HViewport : %-24s",
                (aspect_mode == BIFROST_ASPECT_WIDESCREEN_400x240)
                    ? "400x240 True 15:9 (0.8x)"
                    : "320x240 Exact 4:3");
        }
    }

    tex_cache_clear_all();
    linearFree(s_vbo);
    shaderProgramFree(&s_program);
    DVLB_Free(s_vsh_dvlb);
    C3D_Fini();
    gfxExit();
    return 0;
}
