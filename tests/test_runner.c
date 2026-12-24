#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "bifrost_demo_scene.h"

#define ASSERT_TRUE(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg)); \
        return 1; \
    } \
} while (0)

#define ASSERT_NEAR(a, b, eps, msg) do { \
    float _da = (float)(a), _db = (float)(b); \
    if (fabsf(_da - _db) > (eps)) { \
        fprintf(stderr, "[FAIL] %s:%d: %s (got %.5f, expected %.5f)\n", __FILE__, __LINE__, (msg), _da, _db); \
        return 1; \
    } \
} while (0)

static int test_vram_15bit_codec(void) {
    static uint16_t vram[BIFROST_VRAM_PIXELS];
    static uint8_t  tx[4096];
    static uint8_t  rx[4096];

    for (size_t i = 0; i < sizeof(tx); i++) {
        tx[i] = (uint8_t)((i * 73u + 19u) & 0xFFu);
    }

    /* 1. Pure 2D fallback: when sync bar is absent, decoder returns NO_SYNC */
    memset(vram, 0x12, sizeof(vram));
    BifrostPacketHeader hdr;
    ASSERT_TRUE(
        bifrost_decode_vram_frame(vram, &hdr, rx, sizeof(rx)) == BIFROST_ERR_NO_SYNC,
        "2D screen without sync bar must return BIFROST_ERR_NO_SYNC"
    );

    /* 2. Lossless round-trip across odd byte lengths & bit-15 stripping */
    const uint16_t lengths[] = { 0, 1, 7, 15, 16, 257, 4096 };
    for (size_t t = 0; t < sizeof(lengths) / sizeof(lengths[0]); t++) {
        uint16_t len = lengths[t];
        BifrostStatus st = bifrost_encode_vram_frame(
            vram,
            BIFROST_PKT_GXFIFO,
            BIFROST_FLAG_FRAME_END | BIFROST_FLAG_WIDESCREEN_15_9,
            1000u + (uint32_t)t,
            tx,
            len
        );
        ASSERT_TRUE(st == BIFROST_OK, "bifrost_encode_vram_frame must succeed");

        /* Simulate DS MODE_FB0 -> LGYFB1 stripping bit 15 on every pixel */
        for (size_t p = 0; p < BIFROST_VRAM_PIXELS; p++) {
            vram[p] &= 0x7FFFu;
        }

        memset(rx, 0, sizeof(rx));
        st = bifrost_decode_vram_frame(vram, &hdr, rx, sizeof(rx));
        ASSERT_TRUE(st == BIFROST_OK, "bifrost_decode_vram_frame must succeed after bit-15 strip");
        ASSERT_TRUE(hdr.frame_id == 1000u + (uint32_t)t, "frame_id mismatch");
        ASSERT_TRUE(hdr.payload_len == len, "payload_len mismatch");
        ASSERT_TRUE(hdr.pkt_type == BIFROST_PKT_GXFIFO, "pkt_type mismatch");
        if (len > 0) {
            ASSERT_TRUE(memcmp(tx, rx, len) == 0, "payload bytes must round-trip bit-identically");
        }
    }

    /* 3. Single-bit payload corruption must trigger CRC-16 failure */
    vram[BIFROST_SYNC_PIXELS + 20] ^= 0x0004u;
    ASSERT_TRUE(
        bifrost_decode_vram_frame(vram, &hdr, rx, sizeof(rx)) == BIFROST_ERR_CRC_MISMATCH,
        "Corrupted pixel must trigger BIFROST_ERR_CRC_MISMATCH"
    );

    printf("  [PASS] 15-bit VRAM_A packet codec & CRC-16 verification\n");
    return 0;
}

static int test_gxfifo_matrix_and_primitives(void) {
    uint32_t cmd_buf[512];
    BifrostGxWriter w;
    bifrost_gxw_init(&w, cmd_buf, 512);

    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_PROJECTION);
    bifrost_gxw_mtx_perspective(&w, 60.0f, 4.0f / 3.0f, 0.1f, 40.0f);

    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_POSITION);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_mtx_trans(&w, 2.0f, -1.0f, -5.0f);

    /* Push & apply nested translation + 2x scale */
    bifrost_gxw_mtx_push(&w);
    bifrost_gxw_mtx_trans(&w, 1.0f, 3.0f, 0.0f);
    bifrost_gxw_mtx_scale(&w, 2.0f, 2.0f, 2.0f);

    /* Emit 1 quad -> should triangulate to 6 vertices in transformed view space */
    bifrost_gxw_begin(&w, GX_PRIM_QUADS);
    bifrost_gxw_color_rgb8(&w, 248, 0, 0);
    bifrost_gxw_vtx16(&w, 1.0f, 0.0f, 0.0f); /* View X = (2 + 1) + 2*1 = 5.0, Y = (-1 + 3) = 2.0, Z = -5.0 */
    bifrost_gxw_vtx16(&w, 2.0f, 0.0f, 0.0f);
    bifrost_gxw_vtx16(&w, 2.0f, 1.0f, 0.0f);
    bifrost_gxw_vtx16(&w, 1.0f, 1.0f, 0.0f);
    bifrost_gxw_end(&w);

    /* Pop back to parent matrix (2, -1, -5) and emit TRI_STRIP with 4 verts -> 2 tris (6 verts) */
    bifrost_gxw_mtx_pop(&w, 1);
    bifrost_gxw_begin(&w, GX_PRIM_TRI_STRIP);
    bifrost_gxw_vtx16(&w, 0.0f, 0.0f, 0.0f); /* View = (2, -1, -5) */
    bifrost_gxw_vtx_diff(&w, 0.0625f, 0.0f, 0.0f); /* +256/4096 = +0.0625 within DS 10-bit VTX_DIFF range */
    bifrost_gxw_vtx16(&w, 0.0f, 0.5f, 0.0f);
    bifrost_gxw_vtx16(&w, 0.5f, 0.5f, 0.0f);
    bifrost_gxw_end(&w);
    bifrost_gxw_swap_buffers(&w, 0);

    BifrostGxState gx;
    bifrost_gx_init(&gx);

    BifrostTriVertex tris[64];
    size_t nverts = bifrost_gx_execute(&gx, cmd_buf, w.len, tris, 64);
    ASSERT_TRUE(nverts == 12u, "1 quad (6) + 4-vert tri-strip (6) must produce 12 triangle vertices");
    ASSERT_TRUE(gx.frame_swapped, "GX_CMD_SWAP_BUFFERS must mark frame_swapped");

    /* Verify nested transform on first quad vertex */
    ASSERT_NEAR(tris[0].x,  5.0f, 0.01f, "Nested MTX_TRANS + MTX_SCALE X");
    ASSERT_NEAR(tris[0].y,  2.0f, 0.01f, "Nested MTX_TRANS + MTX_SCALE Y");
    ASSERT_NEAR(tris[0].z, -5.0f, 0.01f, "Nested MTX_TRANS + MTX_SCALE Z");
    ASSERT_NEAR(tris[0].r,  1.0f, 0.01f, "Vertex red channel");

    /* Verify MTX_POP restored parent translation (2, -1, -5) + VTX_DIFF (+0.0625 X) */
    ASSERT_NEAR(tris[6].x,  2.0f,    0.01f,  "Popped parent X");
    ASSERT_NEAR(tris[6].y, -1.0f,    0.01f,  "Popped parent Y");
    ASSERT_NEAR(tris[7].x,  2.0625f, 0.002f, "VTX_DIFF +0.0625 X");

    /* Verify 400x240 widescreen (0.8x horizontal focal multiplier) vs 320x240 4:3 */
    float p_wide[4][4], p_43[4][4];
    bifrost_gx_get_pica_projection(&gx, BIFROST_ASPECT_WIDESCREEN_400x240, p_wide);
    bifrost_gx_get_pica_projection(&gx, BIFROST_ASPECT_PILLARBOX_320x240,  p_43);
    ASSERT_NEAR(p_wide[0][0], p_43[0][0] * 0.8f, 0.001f, "400x240 widescreen must scale proj[0][0] by 0.8x");
    ASSERT_NEAR(p_wide[1][1], p_43[1][1],        0.001f, "Vertical focal length must remain identical");

    printf("  [PASS] GXFIFO matrix stack, fixed-point vertices, strips/quads & 15:9 projection\n");
    return 0;
}

static int test_end_to_end_demo_pipeline(void) {
    static uint32_t tx_words[1024];
    static uint32_t rx_words[1024];
    static uint16_t vram[BIFROST_VRAM_PIXELS];
    static BifrostTriVertex tris[256];

    size_t word_len = bifrost_build_demo_gxfifo_frame(tx_words, 1024, 37.5f);
    ASSERT_TRUE(word_len > 40u && word_len < 512u, "Demo GXFIFO command stream length sanity check");

    BifrostStatus st = bifrost_encode_vram_frame(
        vram,
        BIFROST_PKT_GXFIFO,
        BIFROST_FLAG_FRAME_END | BIFROST_FLAG_WIDESCREEN_15_9,
        42u,
        tx_words,
        (uint16_t)(word_len * sizeof(uint32_t))
    );
    ASSERT_TRUE(st == BIFROST_OK, "Demo frame encode into VRAM_A");

    BifrostPacketHeader hdr;
    st = bifrost_decode_vram_frame(vram, &hdr, rx_words, sizeof(rx_words));
    ASSERT_TRUE(st == BIFROST_OK, "Demo frame decode from VRAM_A");
    ASSERT_TRUE(hdr.payload_len == word_len * sizeof(uint32_t), "Decoded byte length matches GXFIFO stream");

    BifrostGxState gx;
    bifrost_gx_init(&gx);
    size_t nverts = bifrost_gx_execute(&gx, rx_words, word_len, tris, 256);

    /* 6 cube quads (36 verts) + 4 satellite pyramid tris (12 verts) = 48 triangle vertices */
    ASSERT_TRUE(nverts == 48u, "Demo scene must decode to 48 triangle vertices (16 triangles)");
    ASSERT_TRUE(gx.frame_swapped, "Demo scene must commit frame via SWAP_BUFFERS");

    /* Verify all demo scenes fit inside 1024 GXFIFO words (4096 B VRAM_A payload) */
    for (int s = 0; s < (int)BIFROST_SCENE_COUNT; s++) {
        BifrostDemoSceneId id = (BifrostDemoSceneId)s;
        size_t slen = bifrost_build_demo_scene(tx_words, 1024, id, 22.5f);
        ASSERT_TRUE(slen > 20u && slen <= 1024u, "Scene GXFIFO stream must fit in 1024 words");
        ASSERT_TRUE(bifrost_demo_scene_name(id) != NULL, "Scene name must be non-null");
        bifrost_gx_init(&gx);
        size_t snverts = bifrost_gx_execute(&gx, tx_words, slen, tris, 256);
        ASSERT_TRUE(snverts >= 3u && (snverts % 3u) == 0u, "Scene must emit complete triangles");
        ASSERT_TRUE(gx.frame_swapped, "Scene must end with SWAP_BUFFERS");
    }

    printf("  [PASS] End-to-end Demo Scene -> 15-bit VRAM_A (%u B) -> GXFIFO -> 48 PICA200 vertices (+ %d scenes OK)\n",
           (unsigned)hdr.payload_len, (int)BIFROST_SCENE_COUNT);
    return 0;
}

static uint32_t expand_rgb555_to_lgyfb_rgba8(uint16_t p) {
    uint32_t r5 = (uint32_t)(p & 0x1Fu);
    uint32_t g5 = (uint32_t)((p >> 5u) & 0x1Fu);
    uint32_t b5 = (uint32_t)((p >> 10u) & 0x1Fu);
    uint32_t r6 = r5 << 1u;
    uint32_t g6 = g5 << 1u;
    uint32_t b6 = b5 << 1u;
    uint32_t r8 = (r6 << 2u) | (r6 >> 4u);
    uint32_t g8 = (g6 << 2u) | (g6 >> 4u);
    uint32_t b8 = (b6 << 2u) | (b6 >> 4u);
    return (r8 << 24u) | (g8 << 16u) | (b8 << 8u) | 0xFFu;
}

static int test_morton_rgba8_codec(void) {
    static const uint8_t morton_x[8] = { 0u, 1u, 4u, 5u, 16u, 17u, 20u, 21u };
    static uint16_t vram[BIFROST_VRAM_PIXELS];
    static uint32_t morton_buf[BIFROST_VRAM_PIXELS];
    static uint8_t  tx[2048];
    static uint8_t  rx[2048];

    for (size_t i = 0; i < sizeof(tx); i++) {
        tx[i] = (uint8_t)((i * 131u + 53u) & 0xFFu);
    }

    BifrostPacketHeader hdr;
    memset(morton_buf, 0x22, sizeof(morton_buf));
    ASSERT_TRUE(
        bifrost_decode_morton_rgba8_frame(morton_buf, &hdr, rx, sizeof(rx)) == BIFROST_ERR_NO_SYNC,
        "Morton buffer without sync bar must return BIFROST_ERR_NO_SYNC"
    );

    const uint16_t lengths[] = { 0, 1, 15, 16, 257, 2048 };
    for (size_t t = 0; t < sizeof(lengths) / sizeof(lengths[0]); t++) {
        uint16_t len = lengths[t];
        memset(vram, 0, sizeof(vram));
        BifrostStatus st = bifrost_encode_vram_frame(
            vram,
            BIFROST_PKT_GXFIFO,
            BIFROST_FLAG_FRAME_END | BIFROST_FLAG_PILLARBOX_4_3,
            5000u + (uint32_t)t,
            tx,
            len
        );
        ASSERT_TRUE(st == BIFROST_OK, "encode for Morton RGBA8 test must succeed");

        for (size_t idx = 0; idx < BIFROST_VRAM_PIXELS; idx++) {
            size_t x = idx & 0xFFu;
            size_t y = idx >> 8u;
            size_t tile_idx = ((y >> 3u) << 5u) | (x >> 3u);
            size_t morton = (size_t)morton_x[x & 7u] | ((size_t)morton_x[y & 7u] << 1u);
            morton_buf[(tile_idx << 6u) | morton] = expand_rgb555_to_lgyfb_rgba8(vram[idx]);
        }

        /* Verify hardware-observed White/Red/Green/Tile1 offsets */
        if (t == 0) {
            ASSERT_TRUE(morton_buf[0] == 0xFBFBFBFFu, "White pixel at +0 must be 0xFBFBFBFF");
            ASSERT_TRUE(morton_buf[1] == 0xFB0000FFu, "Red pixel at +4 must be 0xFB0000FF");
            ASSERT_TRUE(morton_buf[4] == 0x00FB00FFu, "Green pixel at +16 must be 0x00FB00FF");
        }

        memset(rx, 0, sizeof(rx));
        st = bifrost_decode_morton_rgba8_frame(morton_buf, &hdr, rx, sizeof(rx));
        ASSERT_TRUE(st == BIFROST_OK, "bifrost_decode_morton_rgba8_frame must succeed");
        ASSERT_TRUE(hdr.frame_id == 5000u + (uint32_t)t, "Morton frame_id mismatch");
        ASSERT_TRUE(hdr.payload_len == len, "Morton payload_len mismatch");
        ASSERT_TRUE(hdr.flags == (BIFROST_FLAG_FRAME_END | BIFROST_FLAG_PILLARBOX_4_3), "Morton flags mismatch");
        if (len > 0) {
            ASSERT_TRUE(memcmp(tx, rx, len) == 0, "Morton payload must round-trip bit-identically");
        }
    }

    /* Single-bit corruption in Tile 1 header pixel (x=8, y=0, magic) must fail magic check */
    morton_buf[0x40 + 0x00] ^= 0x00008000u;
    ASSERT_TRUE(
        bifrost_decode_morton_rgba8_frame(morton_buf, &hdr, rx, sizeof(rx)) == BIFROST_ERR_BAD_MAGIC,
        "Corrupted Morton RGBA8 header pixel must trigger BIFROST_ERR_BAD_MAGIC"
    );
    morton_buf[0x40 + 0x00] ^= 0x00008000u;

    /* Single-bit corruption in Tile 3 payload pixel (x=24, y=0) must fail CRC-16 */
    morton_buf[0xC0 + 0x00] ^= 0x00008000u; /* flip B4 bit inside RGBA8 */
    ASSERT_TRUE(
        bifrost_decode_morton_rgba8_frame(morton_buf, &hdr, rx, sizeof(rx)) == BIFROST_ERR_CRC_MISMATCH,
        "Corrupted Morton RGBA8 pixel must trigger BIFROST_ERR_CRC_MISMATCH"
    );

    printf("  [PASS] 8x8 Morton Z-order RGBA8 BFR1 decoder & CRC-16 verification\n");
    return 0;
}

int main(void) {
    printf("=== Project Bifrost Host Test Suite ===\n");
    if (test_vram_15bit_codec() != 0)          return 1;
    if (test_morton_rgba8_codec() != 0)        return 1;
    if (test_gxfifo_matrix_and_primitives() != 0) return 1;
    if (test_end_to_end_demo_pipeline() != 0)  return 1;
    printf("=== ALL HOST TESTS PASSED ===\n");
    return 0;
}
