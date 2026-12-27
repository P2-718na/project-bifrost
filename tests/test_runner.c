#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "bifrost_texture.h"
#include "bifrost_dl_cache.h"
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
    ASSERT_TRUE(sizeof(BifrostTriVertex) == 24u, "BifrostTriVertex must be compact 24 B");
    ASSERT_NEAR(tris[0].z, -5.0f, 0.01f, "Nested MTX_TRANS + MTX_SCALE Z");
    ASSERT_TRUE(tris[0].r == 255u, "Vertex red channel");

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

    const uint16_t lengths[] = { 0, 1, 2, 7, 13, 14, 15, 16, 28, 29, 30, 257, 2048 };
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
        BifrostPacketHeader peek_hdr;
        st = bifrost_peek_morton_rgba8_header(morton_buf, &peek_hdr);
        ASSERT_TRUE(st == BIFROST_OK, "bifrost_peek_morton_rgba8_header must succeed");
        ASSERT_TRUE(peek_hdr.magic == BIFROST_PACKET_MAGIC, "peek magic mismatch");
        ASSERT_TRUE(peek_hdr.pkt_type == BIFROST_PKT_GXFIFO, "peek pkt_type mismatch");
        ASSERT_TRUE(peek_hdr.flags == (BIFROST_FLAG_FRAME_END | BIFROST_FLAG_PILLARBOX_4_3), "peek flags mismatch");
        ASSERT_TRUE(peek_hdr.frame_id == 5000u + (uint32_t)t, "peek frame_id mismatch");
        ASSERT_TRUE(peek_hdr.payload_len == len, "peek payload_len mismatch");

        memset(rx, 0xAA, sizeof(rx));
        st = bifrost_unpack_morton_rgba8_payload(morton_buf, &peek_hdr, rx, sizeof(rx));
        ASSERT_TRUE(st == BIFROST_OK, "bifrost_unpack_morton_rgba8_payload must succeed");
        if (len > 0) {
            ASSERT_TRUE(memcmp(tx, rx, len) == 0, "Unrolled Morton payload unpack must match tx");
            ASSERT_TRUE(bifrost_crc16_ccitt(rx, len) == peek_hdr.payload_crc16, "Deferred CRC-16 must match header");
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

static int test_bundle_and_tex_delta_and_formats(void) {
    static BifrostTexMemory mem;
    static uint8_t cur_vram[8192];
    static uint8_t shd_vram[8192];
    static uint8_t delta[16384];
    static uint8_t bundle[24576];
    static uint8_t rgba[16 * 16 * 4];
    static uint32_t tx_words[1024];
    static uint16_t vram_a[BIFROST_VRAM_PIXELS];
    static uint32_t morton[BIFROST_VRAM_PIXELS];
    static uint8_t rx_bundle[24576];

    bifrost_tex_mem_init(&mem);

    /* 1. BIFROST_PKT_BUNDLE append + 4-byte alignment + iterate */
    const uint8_t odd_bytes[3] = { 0x11u, 0x22u, 0x33u };
    const uint32_t aligned_word = 0xDEADBEEFu;
    size_t boff = 0u;
    boff = bifrost_bundle_append(bundle, sizeof(bundle), boff, BIFROST_PKT_TEX_DELTA, 0u, odd_bytes, 3u);
    ASSERT_TRUE(boff == 8u, "3-byte sub-packet must pad to 8 bytes (4 hdr + 4 data)");
    boff = bifrost_bundle_append(bundle, sizeof(bundle), boff, BIFROST_PKT_GXFIFO, 1u, &aligned_word, 4u);
    ASSERT_TRUE(boff == 16u, "Second sub-packet must end at offset 16");

    size_t cur = 0u;
    BifrostSubPacketHeader sh;
    const uint8_t *sd = NULL;
    ASSERT_TRUE(bifrost_bundle_next(bundle, boff, &cur, &sh, &sd), "Must read sub-packet 0");
    ASSERT_TRUE(sh.pkt_type == BIFROST_PKT_TEX_DELTA && sh.len == 3u, "Sub-packet 0 mismatch");
    ASSERT_TRUE(memcmp(sd, odd_bytes, 3u) == 0, "Sub-packet 0 bytes mismatch");
    ASSERT_TRUE(bifrost_bundle_next(bundle, boff, &cur, &sh, &sd), "Must read sub-packet 1");
    ASSERT_TRUE(sh.pkt_type == BIFROST_PKT_GXFIFO && sh.flags == 1u && sh.len == 4u, "Sub-packet 1 mismatch");
    ASSERT_TRUE((((uintptr_t)sd) & 3u) == 0u || memcmp(sd, &aligned_word, 4u) == 0, "Sub-packet 1 value mismatch");
    ASSERT_TRUE(!bifrost_bundle_next(bundle, boff, &cur, &sh, &sd), "Bundle must terminate cleanly");

    /* 2. 4 KB block differ + CLEAR flag */
    memset(cur_vram, 0, sizeof(cur_vram));
    memset(shd_vram, 0, sizeof(shd_vram));
    cur_vram[4096 + 5] = 0xABu;
    size_t emitted = 0u;
    size_t dlen = bifrost_tex_diff_4kb_blocks(delta, sizeof(delta), BIFROST_TEX_BANK_VRAM, cur_vram, shd_vram, sizeof(cur_vram), &emitted);
    ASSERT_TRUE(emitted == 1u && dlen == sizeof(BifrostTexDeltaChunk) + 4096u, "Diff must emit exactly 1 dirty 4KB block");
    ASSERT_TRUE(bifrost_tex_apply_delta(&mem, delta, dlen) == 1, "Apply dirty 4KB block");
    ASSERT_TRUE(mem.tex_vram[4096 + 5] == 0xABu && mem.tex_gen == 2u, "Dirty block byte & tex_gen update");

    /* Zero out block -> diff must emit compact CLEAR chunk (0 data bytes) */
    cur_vram[4096 + 5] = 0x00u;
    dlen = bifrost_tex_diff_4kb_blocks(delta, sizeof(delta), BIFROST_TEX_BANK_VRAM, cur_vram, shd_vram, sizeof(cur_vram), &emitted);
    ASSERT_TRUE(emitted == 1u && dlen == sizeof(BifrostTexDeltaChunk), "Clear block must emit header-only chunk");
    ASSERT_TRUE(bifrost_tex_apply_delta(&mem, delta, dlen) == 1, "Apply CLEAR chunk");
    ASSERT_TRUE(mem.tex_vram[4096 + 5] == 0x00u && mem.tex_gen == 3u, "CLEAR chunk must zero byte & bump tex_gen");

    /* Bounds-check rejection on OOB delta chunk */
    BifrostTexDeltaChunk bad_ch = { BIFROST_TEX_VRAM_SIZE, 16u, BIFROST_TEX_BANK_VRAM, 0u };
    ASSERT_TRUE(bifrost_tex_apply_delta(&mem, &bad_ch, sizeof(bad_ch)) < 0, "OOB chunk must be rejected");

    /* 3. Verify all 7 active DS texture formats */
    bifrost_tex_mem_init(&mem);
    /* Write pure red (0x001F), pure green (0x03E0), pure blue (0x7C00), white (0x7FFF) into palette */
    const uint16_t red5 = 0x001Fu, grn5 = 0x03E0u, blu5 = 0x7C00u, wht5 = 0x7FFFu;
    /* A3I5 (fmt 1): idx=1 (green), a3=4 -> a5=(4<<2)|(4>>1)=18 -> a8=(18<<3)|(18>>2)=148 */
    mem.pltt_vram[2] = (uint8_t)(grn5 & 0xFFu); mem.pltt_vram[3] = (uint8_t)(grn5 >> 8u);
    mem.tex_vram[0] = (uint8_t)((4u << 5u) | 1u);
    uint32_t tp = bifrost_tex_make_param(0u, 8u, 8u, BIFROST_TEX_FMT_A3I5, 0u);
    ASSERT_TRUE(bifrost_tex_decode_rgba8(&mem, tp, 0u, rgba, sizeof(rgba)), "Decode A3I5");
    ASSERT_TRUE(rgba[0] == 0u && rgba[1] == 255u && rgba[2] == 0u && rgba[3] == 148u, "A3I5 texel 0 mismatch");

    /* 4COLOR 2bpp (fmt 2) with pltt_base=2 (byte 0x10 via <<3) + color0_transparent */
    mem.pltt_vram[0x12] = (uint8_t)(blu5 & 0xFFu); mem.pltt_vram[0x13] = (uint8_t)(blu5 >> 8u);
    mem.tex_vram[0x100] = 0x04u; /* px0=0 (trans), px1=1 (blue) */
    tp = bifrost_tex_make_param(0x100u, 8u, 8u, BIFROST_TEX_FMT_4COLOR, BIFROST_TEX_FLAG_COLOR0_TRANSP);
    ASSERT_TRUE(bifrost_tex_decode_rgba8(&mem, tp, 2u, rgba, sizeof(rgba)), "Decode 4COLOR 2bpp");
    ASSERT_TRUE(rgba[3] == 0u, "2bpp color0 must be transparent");
    ASSERT_TRUE(rgba[4] == 0u && rgba[5] == 0u && rgba[6] == 255u && rgba[7] == 255u, "2bpp pltt_base<<3 texel 1 mismatch");

    /* 16COLOR 4bpp (fmt 3) with color0_transparent */
    mem.pltt_vram[0x22] = (uint8_t)(red5 & 0xFFu); mem.pltt_vram[0x23] = (uint8_t)(red5 >> 8u);
    mem.tex_vram[0x200] = 0x10u; /* px0=0, px1=1 */
    tp = bifrost_tex_make_param(0x200u, 8u, 8u, BIFROST_TEX_FMT_16COLOR, BIFROST_TEX_FLAG_COLOR0_TRANSP);
    ASSERT_TRUE(bifrost_tex_decode_rgba8(&mem, tp, 2u, rgba, sizeof(rgba)), "Decode 16COLOR 4bpp");
    ASSERT_TRUE(rgba[3] == 0u && rgba[4] == 255u && rgba[7] == 255u, "4bpp texel mismatch");

    /* 256COLOR 8bpp (fmt 4) */
    mem.pltt_vram[0x40 + 42 * 2] = (uint8_t)(wht5 & 0xFFu); mem.pltt_vram[0x40 + 42 * 2 + 1] = (uint8_t)(wht5 >> 8u);
    mem.tex_vram[0x300] = 42u;
    tp = bifrost_tex_make_param(0x300u, 8u, 8u, BIFROST_TEX_FMT_256COLOR, 0u);
    ASSERT_TRUE(bifrost_tex_decode_rgba8(&mem, tp, 4u, rgba, sizeof(rgba)), "Decode 256COLOR 8bpp");
    ASSERT_TRUE(rgba[0] == 255u && rgba[1] == 255u && rgba[2] == 255u && rgba[3] == 255u, "8bpp texel mismatch");

    /* 4x4 compressed (fmt 5): Slot 2 (0x40000) -> Slot 1 index at 0x30000, mode 1 & mode 3 */
    mem.pltt_vram[0x100] = (uint8_t)(red5 & 0xFFu); mem.pltt_vram[0x101] = (uint8_t)(red5 >> 8u);
    mem.pltt_vram[0x102] = (uint8_t)(blu5 & 0xFFu); mem.pltt_vram[0x103] = (uint8_t)(blu5 >> 8u);
    mem.tex_vram[0x40000] = 0xE4u; /* idx 0,1,2,3 */
    uint16_t pidx_m1 = (uint16_t)((1u << 14u) | 0u);
    mem.tex_vram[0x30000] = (uint8_t)(pidx_m1 & 0xFFu); mem.tex_vram[0x30001] = (uint8_t)(pidx_m1 >> 8u);
    tp = bifrost_tex_make_param(0x40000u, 8u, 8u, BIFROST_TEX_FMT_4X4, 0u);
    ASSERT_TRUE(bifrost_tex_decode_rgba8(&mem, tp, 0x10u, rgba, sizeof(rgba)), "Decode 4x4 mode 1 Slot 2");
    ASSERT_TRUE(rgba[0] == 255u && rgba[2] == 0u && rgba[3] == 255u, "4x4 mode 1 c0=red");
    ASSERT_TRUE(rgba[4] == 0u && rgba[6] == 255u && rgba[7] == 255u, "4x4 mode 1 c1=blue");
    ASSERT_TRUE(rgba[8] > 100u && rgba[10] > 100u && rgba[11] == 255u, "4x4 mode 1 c2=blend");
    ASSERT_TRUE(rgba[15] == 0u, "4x4 mode 1 idx 3=transparent");

    /* A5I3 (fmt 6) */
    mem.pltt_vram[0x60 + 2 * 2] = (uint8_t)(red5 & 0xFFu); mem.pltt_vram[0x60 + 2 * 2 + 1] = (uint8_t)(red5 >> 8u);
    mem.tex_vram[0x500] = (uint8_t)((16u << 3u) | 2u); /* a5=16 -> a8=(16<<3)|(16>>2)=132 */
    tp = bifrost_tex_make_param(0x500u, 8u, 8u, BIFROST_TEX_FMT_A5I3, 0u);
    ASSERT_TRUE(bifrost_tex_decode_rgba8(&mem, tp, 6u, rgba, sizeof(rgba)), "Decode A5I3");
    ASSERT_TRUE(rgba[0] == 255u && rgba[1] == 0u && rgba[3] == 132u, "A5I3 texel 0 mismatch");

    /* DIRECT16 (fmt 7): opaque green + transparent pixel */
    uint16_t d0 = (uint16_t)(0x8000u | grn5);
    mem.tex_vram[0x600] = (uint8_t)(d0 & 0xFFu); mem.tex_vram[0x601] = (uint8_t)(d0 >> 8u);
    mem.tex_vram[0x602] = 0x00u; mem.tex_vram[0x603] = 0x00u;
    tp = bifrost_tex_make_param(0x600u, 8u, 8u, BIFROST_TEX_FMT_DIRECT16, 0u);
    ASSERT_TRUE(bifrost_tex_decode_rgba8(&mem, tp, 0u, rgba, sizeof(rgba)), "Decode DIRECT16");
    ASSERT_TRUE(rgba[1] == 255u && rgba[3] == 255u && rgba[7] == 0u, "DIRECT16 alpha mismatch");

    /* 4. Batched execution + TexCoord transform mode 1 */
    BifrostGxWriter w;
    bifrost_gxw_init(&w, tx_words, 1024);
    uint32_t tp_norm = bifrost_tex_make_param(0u, 16u, 16u, BIFROST_TEX_FMT_16COLOR, (1u << 30u));
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_TEXTURE);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_mtx_trans(&w, 4.0f, 0.0f, 0.0f);
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_POSITION);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_teximage_param(&w, tp_norm);
    bifrost_gxw_pltt_base(&w, 1u);
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    bifrost_gxw_texcoord(&w, 4.0f, 8.0f); /* +4.0 trans = 8.0 -> 8/16 = 0.5 */
    bifrost_gxw_vtx16(&w, 0.0f, 0.0f, -2.0f);
    bifrost_gxw_vtx16(&w, 1.0f, 0.0f, -2.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 1.0f, -2.0f);
    bifrost_gxw_end(&w);
    bifrost_gxw_pltt_base(&w, 2u); /* forces second batch */
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    bifrost_gxw_vtx16(&w, 0.0f, 0.0f, -2.0f);
    bifrost_gxw_vtx16(&w, 1.0f, 0.0f, -2.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 1.0f, -2.0f);
    bifrost_gxw_end(&w);

    BifrostGxState gx;
    BifrostTriVertex tris[128];
    BifrostDrawBatch batches[8];
    size_t nbatches = 0u;
    bifrost_gx_init(&gx);
    size_t nv = bifrost_gx_execute_batched(&gx, tx_words, w.len, tris, 128, batches, 8, &nbatches);
    ASSERT_TRUE(nv == 6u && nbatches == 2u, "Batched execution must emit 2 batches of 3 verts");
    ASSERT_NEAR(tris[0].u, 0.5f, 0.002f, "TexCoord mode 1 + /16 normalization U");
    ASSERT_NEAR(tris[0].v, 0.5f, 0.002f, "TexCoord mode 1 + /16 normalization V");

    /* 5. End-to-end Textured Gallery BUNDLE through 15-bit VRAM_A + Morton RGBA8 */
    size_t tdelta_len = bifrost_build_demo_tex_delta(delta, sizeof(delta));
    ASSERT_TRUE(tdelta_len > 100u && tdelta_len < 4096u, "Demo texture delta size sanity check");
    size_t gwords = bifrost_build_demo_scene(tx_words, 1024, BIFROST_SCENE_TEXTURED_GALLERY, 30.0f);
    ASSERT_TRUE(gwords > 40u && gwords <= 1024u, "Textured Gallery GXFIFO must fit in 1024 words");

    boff = 0u;
    boff = bifrost_bundle_append(bundle, sizeof(bundle), boff, BIFROST_PKT_TEX_DELTA, 0u, delta, (uint16_t)tdelta_len);
    boff = bifrost_bundle_append(bundle, sizeof(bundle), boff, BIFROST_PKT_GXFIFO, 0u, tx_words, (uint16_t)(gwords * 4u));
    ASSERT_TRUE(boff > 0u && boff < BIFROST_MAX_FRAME_BYTES, "Textured Gallery bundle fits in VRAM_A");

    ASSERT_TRUE(bifrost_encode_vram_frame(vram_a, BIFROST_PKT_BUNDLE, BIFROST_FLAG_FRAME_END | BIFROST_FLAG_WIDESCREEN_15_9, 99u, bundle, (uint16_t)boff) == BIFROST_OK, "Encode bundle");
    static const uint8_t morton_x[8] = { 0u, 1u, 4u, 5u, 16u, 17u, 20u, 21u };
    for (size_t idx = 0u; idx < BIFROST_VRAM_PIXELS; idx++) {
        size_t x = idx & 0xFFu, y = idx >> 8u;
        size_t ti = ((y >> 3u) << 5u) | (x >> 3u);
        size_t mi = (size_t)morton_x[x & 7u] | ((size_t)morton_x[y & 7u] << 1u);
        morton[(ti << 6u) | mi] = expand_rgb555_to_lgyfb_rgba8(vram_a[idx] & 0x7FFFu);
    }
    BifrostPacketHeader hdr;
    ASSERT_TRUE(bifrost_decode_morton_rgba8_frame(morton, &hdr, rx_bundle, sizeof(rx_bundle)) == BIFROST_OK, "Decode bundle via Morton RGBA8");
    ASSERT_TRUE(hdr.pkt_type == BIFROST_PKT_BUNDLE && hdr.payload_len == boff, "Bundle header round-trip");

    bifrost_tex_mem_init(&mem);
    cur = 0u;
    int sub_cnt = 0;
    while (bifrost_bundle_next(rx_bundle, hdr.payload_len, &cur, &sh, &sd)) {
        if (sh.pkt_type == BIFROST_PKT_TEX_DELTA) {
            ASSERT_TRUE(bifrost_tex_apply_delta(&mem, sd, sh.len) > 0, "Apply gallery delta from bundle");
        } else if (sh.pkt_type == BIFROST_PKT_GXFIFO) {
            bifrost_gx_init(&gx);
            nv = bifrost_gx_execute_batched(&gx, (const uint32_t *)sd, sh.len >> 2u, tris, 128, batches, 8, &nbatches);
            ASSERT_TRUE(nv == 72u && nbatches == 7u, "Gallery must emit 7 batches (24 tris = 72 verts)");
        }
        sub_cnt++;
    }
    ASSERT_TRUE(sub_cnt == 2, "Bundle must contain TEX_DELTA + GXFIFO");

    /* 6. Per-4KB-block dirty overlap tracking & clearing */
    uint8_t blk_data[4] = { 0x12u, 0x34u, 0x56u, 0x78u };
    uint8_t dchunk[32];
    bifrost_tex_mem_init(&mem);
    uint32_t tp16  = bifrost_tex_make_param(0x02000u, 32u, 32u, BIFROST_TEX_FMT_16COLOR, 0u);  /* tex blk 2, pltt blk 1 (0x1000) */
    uint32_t tp4c  = bifrost_tex_make_param(0x04000u, 16u, 16u, BIFROST_TEX_FMT_4COLOR, 0u);   /* tex blk 4, pltt blk 2 (0x2000 >> 3 = 0x400) */
    uint32_t tpdir = bifrost_tex_make_param(0x06000u, 16u, 16u, BIFROST_TEX_FMT_DIRECT16, 0u); /* tex blk 6, ignores pltt */
    uint32_t tp4x4 = bifrost_tex_make_param(0x40000u, 32u, 32u, BIFROST_TEX_FMT_4X4, 0u);      /* tex blk 64 (0x40000), idx blk 48 (0x30000), pltt blk >= 3 (0x3000) */

    ASSERT_TRUE(!bifrost_tex_overlaps_dirty(&mem, tp16, 0x100u), "Clean tex memory must not overlap");

    /* Texel block hit (0x02000) hits 16COLOR only */
    size_t dl = bifrost_tex_delta_append(dchunk, sizeof(dchunk), 0u, BIFROST_TEX_BANK_VRAM, 0x02010u, blk_data, 4u, 0u);
    ASSERT_TRUE(bifrost_tex_apply_delta(&mem, dchunk, dl) == 1, "Apply 16COLOR texel delta");
    ASSERT_TRUE(bifrost_tex_overlaps_dirty(&mem, tp16, 0x100u), "16COLOR must match dirty tex block 2");
    ASSERT_TRUE(!bifrost_tex_overlaps_dirty(&mem, tp4c, 0x400u), "4COLOR must not match tex block 2");
    ASSERT_TRUE(!bifrost_tex_overlaps_dirty(&mem, tpdir, 0u), "DIRECT16 must not match tex block 2");
    ASSERT_TRUE(!bifrost_tex_overlaps_dirty(&mem, tp4x4, 0x300u), "4X4 must not match tex block 2");
    bifrost_tex_clear_dirty(&mem);
    ASSERT_TRUE(!bifrost_tex_overlaps_dirty(&mem, tp16, 0x100u), "clear_dirty must reset overlap");

    /* 4COLOR << 3 palette base hit (0x2000 = 0x400 << 3) */
    dl = bifrost_tex_delta_append(dchunk, sizeof(dchunk), 0u, BIFROST_TEX_BANK_PLTT, 0x2000u, blk_data, 4u, 0u);
    ASSERT_TRUE(bifrost_tex_apply_delta(&mem, dchunk, dl) == 1, "Apply 4COLOR palette delta");
    ASSERT_TRUE(bifrost_tex_overlaps_dirty(&mem, tp4c, 0x400u), "4COLOR must match pltt_base << 3");
    ASSERT_TRUE(!bifrost_tex_overlaps_dirty(&mem, tp16, 0x100u), "16COLOR at 0x1000 must not match pltt 0x2000");
    ASSERT_TRUE(!bifrost_tex_overlaps_dirty(&mem, tpdir, 0x200u), "DIRECT16 must ignore palette delta");
    bifrost_tex_clear_dirty(&mem);

    /* 4X4 Slot 1 index block (0x30000) & palette block (>= pal_base_4) */
    dl = bifrost_tex_delta_append(dchunk, sizeof(dchunk), 0u, BIFROST_TEX_BANK_VRAM, 0x30000u, blk_data, 4u, 0u);
    ASSERT_TRUE(bifrost_tex_apply_delta(&mem, dchunk, dl) == 1, "Apply 4X4 Slot 1 index delta");
    ASSERT_TRUE(bifrost_tex_overlaps_dirty(&mem, tp4x4, 0x300u), "4X4 must match Slot 1 index block 0x30000");
    ASSERT_TRUE(!bifrost_tex_overlaps_dirty(&mem, tp16, 0x100u), "16COLOR must not match 0x30000");
    bifrost_tex_clear_dirty(&mem);

    dl = bifrost_tex_delta_append(dchunk, sizeof(dchunk), 0u, BIFROST_TEX_BANK_PLTT, 0x4000u, blk_data, 4u, 0u);
    ASSERT_TRUE(bifrost_tex_apply_delta(&mem, dchunk, dl) == 1, "Apply 4X4 palette delta at 0x4000");
    ASSERT_TRUE(bifrost_tex_overlaps_dirty(&mem, tp4x4, 0x300u), "4X4 must match palette block >= pal_base_4");
    ASSERT_TRUE(!bifrost_tex_overlaps_dirty(&mem, tp4x4, 0x500u), "4X4 at pal_base 0x5000 must not match 0x4000");
    bifrost_tex_clear_dirty(&mem);

    printf("  [PASS] BUNDLE framing, TEX_DELTA (4KB diff/clear), all 7 DS texture formats & Gallery (%u B)\n",
           (unsigned)boff);
    return 0;
}

static int test_lighting_and_polygon_attr(void) {
    /* Protect arm11_renderer fixed 8 KB WRAM slot (0x00204000..0x00205FFF) */
    ASSERT_TRUE(sizeof(BifrostGxState) <= 8192u, "BifrostGxState must fit inside 8 KB ARM11 WRAM slot");

    static uint32_t words[1024];
    BifrostGxWriter w;
    bifrost_gxw_init(&w, words, 1024);

    /* 1. POS_VECTOR mode: rotation updates vec_curr, MTX_SCALE leaves vec_curr untouched */
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_POS_VECTOR);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_mtx_scale(&w, 3.0f, 3.0f, 3.0f);
    bifrost_gxw_mtx_rot_xyz_deg(&w, 0.0f, 90.0f, 0.0f);

    /* Light 0 pointing along -Z (towards viewer origin, illuminates +Z normals in view space) */
    bifrost_gxw_mtx_push(&w);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_light_vector(&w, 0u, 0.0f, 0.0f, -1.0f);
    bifrost_gxw_light_color(&w, 0u, 0x001Fu); /* pure red light */
    bifrost_gxw_mtx_pop(&w, 1);

    /* White diffuse, zero ambient, white specular, zero emission, shininess table ON */
    uint8_t shine[128];
    for (int i = 0; i < 128; i++) shine[i] = (uint8_t)(i * 2); /* 0 at index 0 -> 254 at index 127 */
    bifrost_gxw_shininess(&w, shine);
    bifrost_gxw_dif_amb(&w, 0x7FFFu, 0x0000u, false);
    bifrost_gxw_spe_emi(&w, 0x7FFFu, 0x0000u, true);

    /* Enable only Light 0, FRONT+BACK, alpha 31 */
    bifrost_gxw_polygon_attr(&w, (31u << GX_POLYATTR_ALPHA_SHIFT) | GX_POLYATTR_FRONT | GX_POLYATTR_BACK | 0x01u);

    /* Local normal (+1, 0, 0) rotated +90 deg Y -> view normal (0, 0, -1)?
     * Check row-vector Y rot: [cos 0 -sin; 0 1 0; sin 0 cos], at 90 deg -> (0, 0, -1).
     * Wait: (-1, 0, 0) rotated +90 deg Y -> (0, 0, +1), facing Light 0 (0, 0, -1)! */
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    bifrost_gxw_normal(&w, -1.0f, 0.0f, 0.0f); /* lit by red light */
    bifrost_gxw_vtx16(&w, 0.0f, 0.0f, -2.0f);
    bifrost_gxw_normal(&w,  1.0f, 0.0f, 0.0f); /* back-facing: dark (0,0,0) */
    bifrost_gxw_vtx16(&w, 1.0f, 0.0f, -2.0f);
    bifrost_gxw_normal(&w, -1.0f, 0.0f, 0.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 1.0f, -2.0f);
    /* Change POLYGON_ATTR mid-BEGIN (must NOT take effect until next BEGIN_VTXS!) */
    bifrost_gxw_polygon_attr(&w, (0u << GX_POLYATTR_ALPHA_SHIFT) | GX_POLYATTR_FRONT | GX_POLYATTR_BACK);
    bifrost_gxw_end(&w);

    /* Next primitive latches alpha=0 wireframe (cur_a=1.0) + DIF_AMB bit15 sets vtx color */
    bifrost_gxw_dif_amb(&w, 0x03E0u, 0x0000u, true); /* pure green */
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    bifrost_gxw_vtx16(&w, 0.0f, 0.0f, -2.0f);
    bifrost_gxw_vtx16(&w, 1.0f, 0.0f, -2.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 1.0f, -2.0f);
    bifrost_gxw_end(&w);

    /* UV transform mode 2 (NORMAL) and mode 3 (VERTEX) */
    uint32_t tp_nrm = bifrost_tex_make_param(0u, 16u, 16u, BIFROST_TEX_FMT_16COLOR, (2u << 30u));
    uint32_t tp_vtx = bifrost_tex_make_param(0u, 16u, 16u, BIFROST_TEX_FMT_16COLOR, (3u << 30u));
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_TEXTURE);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_mtx_scale(&w, 16.0f, 16.0f, 16.0f);
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_POSITION);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_texcoord(&w, 4.0f, 4.0f);
    bifrost_gxw_teximage_param(&w, tp_nrm);
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    bifrost_gxw_normal(&w, 0.5f, 0.25f, 0.0f); /* raw(4) + 0.5*16/16 = 4.5 -> /16 = 0.28125 */
    bifrost_gxw_vtx16(&w, 0.0f, 0.0f, -2.0f);
    bifrost_gxw_vtx16(&w, 1.0f, 0.0f, -2.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 1.0f, -2.0f);
    bifrost_gxw_end(&w);

    bifrost_gxw_teximage_param(&w, tp_vtx);
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    bifrost_gxw_vtx16(&w, 0.5f, 0.75f, -2.0f); /* raw(4) + 0.5*16/16 = 4.5 -> /16 = 0.28125 */
    bifrost_gxw_vtx16(&w, 1.0f, 0.0f, -2.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 1.0f, -2.0f);
    bifrost_gxw_end(&w);

    BifrostGxState gx;
    BifrostTriVertex tris[32];
    BifrostDrawBatch batches[8];
    size_t nbatches = 0u;
    bifrost_gx_init(&gx);
    size_t nv = bifrost_gx_execute_batched(&gx, words, w.len, tris, 32, batches, 8, &nbatches);
    ASSERT_TRUE(nv == 12u, "Must emit 4 triangles (12 verts)");
    ASSERT_TRUE(nbatches == 4u, "Must emit 4 distinct batches");
    /* Lit vertex: red = 255 (clamped dif+spe), green = 0, blue = 0 */
    ASSERT_TRUE(tris[0].r == 255u, "Lit vertex red channel");
    ASSERT_TRUE(tris[0].g == 0u,   "Lit vertex green channel");
    ASSERT_TRUE(tris[0].a == 255u, "Mid-BEGIN POLYGON_ATTR must not affect active primitive");
    /* Back-facing vertex: clamped to 0 */
    ASSERT_TRUE(tris[1].r == 0u,   "Back-facing vertex must clamp diffuse/spec to 0");
    /* Wireframe alpha=0 latched on second primitive + DIF_AMB bit 15 green */
    ASSERT_TRUE(tris[3].a == 255u, "Alpha=0 wireframe must set cur_a = 1.0");
    ASSERT_TRUE(tris[3].g == 255u, "DIF_AMB bit 15 must update vertex color to green");
    ASSERT_TRUE(((batches[1].polygon_attr >> GX_POLYATTR_ALPHA_SHIFT) & 0x1Fu) == 0u, "Batch 1 alpha=0");
    /* UV modes 2 & 3 */
    ASSERT_NEAR(tris[6].u, 0.28125f, 0.005f, "UV mode 2 (NORMAL) U");
    ASSERT_NEAR(tris[6].v, 0.2656f,  0.005f, "UV mode 2 (NORMAL) V");
    ASSERT_NEAR(tris[9].u, 0.28125f, 0.005f, "UV mode 3 (VERTEX) U");
    ASSERT_NEAR(tris[9].v, 0.2969f,  0.005f, "UV mode 3 (VERTEX) V");

    /* Verify Lit Showcase scene fits comfortably in 1024 words */
    size_t lit_words = bifrost_build_demo_scene(words, 1024, BIFROST_SCENE_LIT_SHOWCASE, 25.0f);
    ASSERT_TRUE(lit_words > 80u && lit_words <= 1024u, "Lit Showcase GXFIFO must fit in 1024 words");

    /* Verify all demo scenes loop seamlessly across 0 deg == 360 deg */
    static uint32_t words_360[1024];
    static BifrostTriVertex v0[256], v360[256];
    for (int s = 0; s < (int)BIFROST_SCENE_COUNT; s++) {
        BifrostDemoSceneId id = (BifrostDemoSceneId)s;
        size_t w0 = bifrost_build_demo_scene(words, 1024, id, 0.0f);
        size_t w360 = bifrost_build_demo_scene(words_360, 1024, id, 360.0f);
        bifrost_gx_init(&gx);
        size_t n0 = bifrost_gx_execute(&gx, words, w0, v0, 256);
        bifrost_gx_init(&gx);
        size_t n360 = bifrost_gx_execute(&gx, words_360, w360, v360, 256);
        ASSERT_TRUE(n0 == n360 && n0 >= 3u, "Scene vertex count must match at 0 and 360 deg");
        for (size_t i = 0; i < n0; i++) {
            ASSERT_NEAR(v0[i].x, v360[i].x, 0.005f, "Loop continuity X mismatch at 360 deg");
            ASSERT_NEAR(v0[i].y, v360[i].y, 0.005f, "Loop continuity Y mismatch at 360 deg");
            ASSERT_NEAR(v0[i].z, v360[i].z, 0.005f, "Loop continuity Z mismatch at 360 deg");
        }
    }

    printf("  [PASS] DS hardware lighting, VECTOR stack, UV modes 2/3, POLYGON_ATTR & Lit Showcase (%u w, state=%u B)\n",
           (unsigned)lit_words, (unsigned)sizeof(BifrostGxState));
    return 0;
}

static int test_commercial_gx_features(void) {
    ASSERT_TRUE(sizeof(BifrostGxState) <= 8192u, "BifrostGxState must fit inside 8 KB ARM11 WRAM slot");
    ASSERT_TRUE(bifrost_gx_cmd_param_words(GX_CMD_BOX_TEST) == 3u, "BOX_TEST param count");
    ASSERT_TRUE(bifrost_gx_cmd_param_words(GX_CMD_POS_TEST) == 2u, "POS_TEST param count");
    ASSERT_TRUE(bifrost_gx_cmd_param_words(GX_CMD_VEC_TEST) == 1u, "VEC_TEST param count");

    static uint32_t words[256];
    BifrostGxWriter w;
    bifrost_gxw_init(&w, words, 256);

    /* 1. Perspective batch */
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_PROJECTION);
    bifrost_gxw_mtx_perspective(&w, 60.0f, 4.0f / 3.0f, 0.1f, 100.0f);
    /* Exercise TEX matrix PUSH/POP */
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_TEXTURE);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_mtx_scale(&w, 2.0f, 3.0f, 1.0f);
    bifrost_gxw_mtx_push(&w);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_mtx_pop(&w, 1);

    /* Emit BOX_TEST / POS_TEST / VEC_TEST before geometry to confirm zero desync */
    uint32_t bt[3] = { 0x11111111u, 0x22222222u, 0x33333333u };
    uint32_t pt[2] = { 0x44444444u, 0x55555555u };
    uint32_t vt[1] = { 0x66666666u };
    bifrost_gxw_cmd(&w, GX_CMD_BOX_TEST, bt, 3);
    bifrost_gxw_cmd(&w, GX_CMD_POS_TEST, pt, 2);
    bifrost_gxw_cmd(&w, GX_CMD_VEC_TEST, vt, 1);

    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_POSITION);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    bifrost_gxw_vtx16(&w, -1.0f, -1.0f, -2.0f);
    bifrost_gxw_vtx16(&w,  1.0f, -1.0f, -2.0f);
    bifrost_gxw_vtx16(&w,  0.0f,  1.0f, -2.0f);
    bifrost_gxw_end(&w);

    /* 2. Orthographic batch (must split batch and keep x_scale == 1.0 in 15:9!) */
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_PROJECTION);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_POSITION);
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    bifrost_gxw_vtx16(&w, -0.5f, -0.5f, 0.0f);
    bifrost_gxw_vtx16(&w,  0.5f, -0.5f, 0.0f);
    bifrost_gxw_vtx16(&w,  0.0f,  0.5f, 0.0f);
    bifrost_gxw_end(&w);

    BifrostGxState gx;
    BifrostTriVertex tris[16];
    BifrostDrawBatch batches[4];
    size_t nbatches = 0u;
    bifrost_gx_init(&gx);
    size_t nv = bifrost_gx_execute_batched(&gx, words, w.len, tris, 16, batches, 4, &nbatches);
    ASSERT_TRUE(nv == 6u, "Commercial GX test must emit 2 triangles (6 verts)");
    ASSERT_TRUE(nbatches == 2u, "Projection change must split draw batches");
    ASSERT_NEAR(gx.tex_curr.m[0], 2.0f, 0.01f, "TEX matrix PUSH/POP m[0]");
    ASSERT_NEAR(gx.tex_curr.m[5], 3.0f, 0.01f, "TEX matrix PUSH/POP m[5]");

    float persp_rows[4][4], ortho_rows[4][4];
    bifrost_gx_build_pica_projection(&batches[0].proj, BIFROST_ASPECT_WIDESCREEN_400x240, persp_rows);
    bifrost_gx_build_pica_projection(&batches[1].proj, BIFROST_ASPECT_WIDESCREEN_400x240, ortho_rows);
    ASSERT_NEAR(persp_rows[0][0], batches[0].proj.m[0] * 0.8f, 0.01f, "Perspective batch gets 0.8x widescreen scale");
    ASSERT_NEAR(ortho_rows[0][0], 1.0f, 0.001f, "Ortho batch stays un-squished (1.0x) in widescreen");

    printf("  [PASS] Commercial GX (BOX/POS/VEC_TEST, TEX push/pop, per-batch proj & ortho auto-bypass, state=%u B)\n",
           (unsigned)sizeof(BifrostGxState));
    return 0;
}

static int test_dl_cache_and_call_dl(void) {
    static BifrostDlCache cache;
    bifrost_dl_cache_init(&cache);

    /* Build a small reusable triangle display list */
    uint32_t dl_words[64];
    BifrostGxWriter dw;
    bifrost_gxw_init(&dw, dl_words, 64);
    bifrost_gxw_color_rgb8(&dw, 255, 64, 32);
    bifrost_gxw_begin(&dw, GX_PRIM_TRIANGLES);
    bifrost_gxw_vtx16(&dw, -1.0f, -1.0f, -2.0f);
    bifrost_gxw_vtx16(&dw,  1.0f, -1.0f, -2.0f);
    bifrost_gxw_vtx16(&dw,  0.0f,  1.0f, -2.0f);
    bifrost_gxw_end(&dw);
    bifrost_gxw_flush_pack(&dw);
    uint32_t dl_bytes = (uint32_t)(dw.len * 4u);

    /* 1. Multi-chunk upload of slot 7 (split cleanly on 4-byte boundary) */
    uint32_t split = (dl_bytes / 2u) & ~3u;
    uint8_t pkt[256];
    BifrostDlDefHeader h0 = { 7u, 0u, dl_bytes, 0u, (uint16_t)split, 0u };
    memcpy(pkt, &h0, sizeof(h0));
    memcpy(pkt + sizeof(h0), dl_words, split);
    ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, pkt, sizeof(h0) + split) == 1,
                "First chunk must apply");
    size_t wc = 0u;
    ASSERT_TRUE(bifrost_dl_cache_lookup(&cache, 7u, &wc) == NULL,
                "Incomplete multi-chunk DL must not be ready");

    BifrostDlDefHeader h1 = { 7u, 0u, dl_bytes, split, (uint16_t)(dl_bytes - split), 0u };
    memcpy(pkt, &h1, sizeof(h1));
    memcpy(pkt + sizeof(h1), ((const uint8_t *)dl_words) + split, dl_bytes - split);
    ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, pkt, sizeof(h1) + (dl_bytes - split)) == 1,
                "Second chunk must apply");
    const uint32_t *looked = bifrost_dl_cache_lookup(&cache, 7u, &wc);
    ASSERT_TRUE(looked != NULL && wc == dw.len, "Completed DL must be ready with exact word count");
    ASSERT_TRUE(cache.active_count == 1u, "active_count must be 1");

    /* 2. Exact equivalence between inline GXFIFO and BUNDLE(DL_DEF + GXFIFO CALL_DL) */
    uint32_t frame_words[16];
    BifrostGxWriter fw;
    bifrost_gxw_init(&fw, frame_words, 16);
    bifrost_gxw_mtx_mode(&fw, GX_MTX_MODE_POSITION);
    bifrost_gxw_mtx_identity(&fw);
    uint32_t slot_param = 7u;
    bifrost_gxw_cmd(&fw, GX_CMD_BIFROST_CALL_DL, &slot_param, 1);
    bifrost_gxw_flush_pack(&fw);

    BifrostGxState gx_inline, gx_cached;
    BifrostTriVertex t_in[8], t_ca[8];
    BifrostDrawBatch b_in[4], b_ca[4];
    size_t nb_in = 0u, nb_ca = 0u;
    bifrost_gx_init(&gx_inline);
    bifrost_gx_init(&gx_cached);

    size_t nv_in = bifrost_gx_execute_batched(&gx_inline, dl_words, dw.len, t_in, 8, b_in, 4, &nb_in);
    size_t nv_ca = bifrost_gx_execute_batched_cached(
        &gx_cached, frame_words, fw.len, &cache, t_ca, 8, b_ca, 4, &nb_ca
    );
    ASSERT_TRUE(nv_in == 3u && nv_ca == 3u, "CALL_DL must emit identical triangle count");
    ASSERT_TRUE(nb_in == nb_ca, "CALL_DL must emit identical batch count");
    for (size_t i = 0u; i < 3u; i++) {
        ASSERT_NEAR(t_in[i].x, t_ca[i].x, 1e-4f, "CALL_DL vertex X parity");
        ASSERT_NEAR(t_in[i].y, t_ca[i].y, 1e-4f, "CALL_DL vertex Y parity");
        ASSERT_TRUE(t_in[i].r == t_ca[i].r, "CALL_DL vertex R parity");
    }

    /* 3. Self-calling DL recursion guard (must terminate cleanly with depth < 2) */
    uint32_t self_dl[4];
    BifrostGxWriter sw;
    bifrost_gxw_init(&sw, self_dl, 4);
    uint32_t self_id = 9u;
    bifrost_gxw_cmd(&sw, GX_CMD_BIFROST_CALL_DL, &self_id, 1);
    bifrost_gxw_flush_pack(&sw);
    uint32_t self_bytes = (uint32_t)(sw.len * 4u);
    BifrostDlDefHeader hs = { 9u, 0u, self_bytes, 0u, (uint16_t)self_bytes, 0u };
    memcpy(pkt, &hs, sizeof(hs));
    memcpy(pkt + sizeof(hs), self_dl, self_bytes);
    ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, pkt, sizeof(hs) + self_bytes) == 1,
                "Self-call DL upload must succeed");
    bifrost_gxw_init(&fw, frame_words, 16);
    bifrost_gxw_cmd(&fw, GX_CMD_BIFROST_CALL_DL, &self_id, 1);
    bifrost_gxw_flush_pack(&fw);
    ASSERT_TRUE(bifrost_gx_execute_batched_cached(
                    &gx_cached, frame_words, fw.len, &cache, t_ca, 8, b_ca, 4, &nb_ca) == 0u,
                "Self-calling DL must terminate cleanly");

    /* 4. CLEAR_ALL flag resets arena & active_count */
    BifrostDlDefHeader hc = { 0u, BIFROST_DL_DEF_FLAG_CLEAR_ALL, 0u, 0u, 0u, 0u };
    ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, &hc, sizeof(hc)) == 1,
                "CLEAR_ALL packet must succeed");
    ASSERT_TRUE(cache.active_count == 0u && cache.pool_used == 0u,
                "CLEAR_ALL must empty DL cache arena");

    /* 5. Bounded FIFO/clock eviction stress test (16 x 32 KB = 512 KB > 384 KB pool) */
    static uint8_t big_pkt[sizeof(BifrostDlDefHeader) + BIFROST_DL_MAX_BYTES];
    static uint32_t big_words[BIFROST_DL_MAX_BYTES / 4u];
    for (uint16_t slot = 0u; slot < 16u; slot++) {
        for (size_t i = 0u; i < BIFROST_DL_MAX_BYTES / 4u; i++) {
            big_words[i] = 0xA5000000u | ((uint32_t)slot << 16u) | (uint32_t)i;
        }
        BifrostDlDefHeader hb = {
            slot, 0u, BIFROST_DL_MAX_BYTES, 0u, (uint16_t)BIFROST_DL_MAX_BYTES, 0u
        };
        memcpy(big_pkt, &hb, sizeof(hb));
        memcpy(big_pkt + sizeof(hb), big_words, BIFROST_DL_MAX_BYTES);
        ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, big_pkt, sizeof(big_pkt)) == 1,
                    "Eviction stress upload must succeed");
        ASSERT_TRUE(cache.pool_used <= BIFROST_DL_POOL_BYTES,
                    "DL cache pool_used must never exceed pool capacity");
    }
    uint32_t live_cnt = 0u;
    for (uint16_t slot = 0u; slot < 256u; slot++) {
        size_t wcnt = 0u;
        const uint32_t *ptr = bifrost_dl_cache_lookup(&cache, slot, &wcnt);
        if (ptr != NULL) {
            live_cnt++;
        }
        if (slot >= 4u && slot <= 15u) {
            ASSERT_TRUE(ptr != NULL && wcnt == (BIFROST_DL_MAX_BYTES / 4u),
                        "Newest 12 evicted-pool slots (4..15, 384 KB exact) must remain ready");
            for (size_t i = 0u; i < wcnt; i++) {
                uint32_t exp = 0xA5000000u | ((uint32_t)slot << 16u) | (uint32_t)i;
                ASSERT_TRUE(ptr[i] == exp, "Retained slot data integrity check");
            }
        } else if (slot < 4u) {
            ASSERT_TRUE(ptr == NULL, "Oldest evicted slots (0..3) must return NULL");
        }
    }
    ASSERT_TRUE(live_cnt == cache.active_count,
                "active_count must match exact count of ready DL slots");

    /* 6. Orphan continuation chunk must be skipped without aborting trailing valid DL */
    uint8_t multi_pkt[256];
    uint32_t orphan_data[2] = { 0xDEADBEEFu, 0xCAFEBABEu };
    uint32_t valid_data[2]  = { 0x11223344u, 0x55667788u };
    BifrostDlDefHeader ho = { 42u, 0u, 16u, 8u, 8u, 0u }; /* orphan continuation */
    BifrostDlDefHeader hv = { 43u, 0u, 8u,  0u, 8u, 0u }; /* valid new DL */
    size_t mo = 0u;
    memcpy(multi_pkt + mo, &ho, sizeof(ho)); mo += sizeof(ho);
    memcpy(multi_pkt + mo, orphan_data, sizeof(orphan_data)); mo += sizeof(orphan_data);
    memcpy(multi_pkt + mo, &hv, sizeof(hv)); mo += sizeof(hv);
    memcpy(multi_pkt + mo, valid_data, sizeof(valid_data)); mo += sizeof(valid_data);
    ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, multi_pkt, mo) == 1,
                "Orphan continuation must be skipped while trailing valid DL applies");
    ASSERT_TRUE(bifrost_dl_cache_lookup(&cache, 42u, &wc) == NULL,
                "Orphan continuation slot must not become ready");
    const uint32_t *vp = bifrost_dl_cache_lookup(&cache, 43u, &wc);
    ASSERT_TRUE(vp != NULL && wc == 2u && vp[0] == 0x11223344u && vp[1] == 0x55667788u,
                "Trailing valid DL after orphan chunk must apply intact");

    /* 7. Explicit LRU touch test: CALL_DL keeps slot 0 hot while slot 1 is evicted */
    ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, &hc, sizeof(hc)) == 1,
                "CLEAR_ALL before LRU test");
    for (uint16_t slot = 0u; slot < 12u; slot++) {
        memset(big_words, 0, sizeof(big_words));
        big_words[0] = 0xB0000000u | (uint32_t)slot;
        BifrostDlDefHeader hb = {
            slot, 0u, BIFROST_DL_MAX_BYTES, 0u, (uint16_t)BIFROST_DL_MAX_BYTES, 0u
        };
        memcpy(big_pkt, &hb, sizeof(hb));
        memcpy(big_pkt + sizeof(hb), big_words, BIFROST_DL_MAX_BYTES);
        ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, big_pkt, sizeof(big_pkt)) == 1,
                    "Fill 384 KB pool for LRU touch test");
    }
    /* Touch slot 0 via CALL_DL so its last_used exceeds slots 1..11 */
    bifrost_gxw_init(&fw, frame_words, 16);
    uint32_t touch_id = 0u;
    bifrost_gxw_cmd(&fw, GX_CMD_BIFROST_CALL_DL, &touch_id, 1);
    bifrost_gxw_flush_pack(&fw);
    bifrost_gx_init(&gx_cached);
    (void)bifrost_gx_execute_batched_cached(
        &gx_cached, frame_words, fw.len, &cache, t_ca, 8, b_ca, 4, &nb_ca
    );
    /* Now upload slot 12 -> must evict slot 1 (LRU), NOT slot 0! */
    memset(big_words, 0, sizeof(big_words));
    big_words[0] = 0xB000000Cu;
    BifrostDlDefHeader h12 = {
        12u, 0u, BIFROST_DL_MAX_BYTES, 0u, (uint16_t)BIFROST_DL_MAX_BYTES, 0u
    };
    memcpy(big_pkt, &h12, sizeof(h12));
    memcpy(big_pkt + sizeof(h12), big_words, BIFROST_DL_MAX_BYTES);
    ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, big_pkt, sizeof(big_pkt)) == 1,
                "Upload slot 12 in LRU touch test");
    ASSERT_TRUE(bifrost_dl_cache_lookup(&cache, 0u, &wc) != NULL,
                "Recently CALL_DL'd slot 0 must stay retained under LRU");
    ASSERT_TRUE(bifrost_dl_cache_lookup(&cache, 1u, &wc) == NULL,
                "Least-recently-used slot 1 must be evicted under LRU");
    ASSERT_TRUE(bifrost_dl_cache_lookup(&cache, 12u, &wc) != NULL,
                "Newly uploaded slot 12 must be ready");

    printf("  [PASS] DL cache (multi-chunk, BUNDLE/CALL_DL parity, recursion guard, CLEAR_ALL, LRU eviction, orphan skip)\n");
    return 0;
}

static int test_pica16_morton_swizzle(void) {
    /* 1. Verify 8x8 Morton Z-order mapping + exact RGBA5551 & RGBA4 bit packing on 16x8 */
    uint8_t src[16 * 8 * 4];
    memset(src, 0, sizeof(src));
    /* (0,0) red opaque, (1,0) green opaque, (0,1) blue transparent, (1,1) white half-alpha, (2,0) cyan, (8,0) tile1 */
    uint8_t p_00[4] = { 255,   0,   0, 255 };
    uint8_t p_10[4] = {   0, 255,   0, 255 };
    uint8_t p_01[4] = {   0,   0, 255,   0 };
    uint8_t p_11[4] = { 255, 255, 255, 128 };
    uint8_t p_20[4] = {   0, 255, 255, 255 };
    uint8_t p_80[4] = { 240,  16, 128, 192 };
    /* (0,7) bottom-left sky-blue -> must land at Morton index 0 after PICA200 V-flip */
    uint8_t p_07[4] = {   0, 128, 255, 255 };
    memcpy(src + ((0 * 16 + 0) * 4), p_00, 4);
    memcpy(src + ((0 * 16 + 1) * 4), p_10, 4);
    memcpy(src + ((1 * 16 + 0) * 4), p_01, 4);
    memcpy(src + ((1 * 16 + 1) * 4), p_11, 4);
    memcpy(src + ((0 * 16 + 2) * 4), p_20, 4);
    memcpy(src + ((0 * 16 + 8) * 4), p_80, 4);
    memcpy(src + ((7 * 16 + 0) * 4), p_07, 4);

    uint16_t out5551[16 * 8];
    uint16_t out4444[16 * 8];
    ASSERT_TRUE(bifrost_tex_swizzle_pica16(src, 16u, 8u, false, out5551), "RGBA5551 swizzle must succeed");
    ASSERT_TRUE(bifrost_tex_swizzle_pica16(src, 16u, 8u, true,  out4444), "RGBA4 swizzle must succeed");

    /* V-flipped Morton indices: y=0 -> dy=7 (my=42), y=1 -> dy=6 (my=40), y=7 -> dy=0 (my=0) */
    ASSERT_TRUE(out5551[0]   == 0x043Fu, "RGBA5551 bottom-left (0,7) flips to index 0");
    ASSERT_TRUE(out5551[42]  == 0xF801u, "RGBA5551 (0,0) red opaque");
    ASSERT_TRUE(out5551[43]  == 0x07C1u, "RGBA5551 (1,0) green opaque");
    ASSERT_TRUE(out5551[40]  == 0x003Eu, "RGBA5551 (0,1) blue transparent");
    ASSERT_TRUE(out5551[41]  == 0xFFFFu, "RGBA5551 (1,1) white a>=128");
    ASSERT_TRUE(out5551[46]  == 0x07FFu, "RGBA5551 (2,0) cyan opaque");
    ASSERT_TRUE(out5551[106] == ((30u << 11) | (2u << 6) | (16u << 1) | 1u), "RGBA5551 tile1 (8,0)");

    ASSERT_TRUE(out4444[0]   == 0x08FFu, "RGBA4 bottom-left (0,7) flips to index 0");
    ASSERT_TRUE(out4444[42]  == 0xF00Fu, "RGBA4 (0,0) red opaque");
    ASSERT_TRUE(out4444[40]  == 0x00F0u, "RGBA4 (0,1) blue transparent");
    ASSERT_TRUE(out4444[41]  == 0xFFF8u, "RGBA4 (1,1) white half-alpha");
    ASSERT_TRUE(out4444[106] == 0xF18Cu, "RGBA4 tile1 (8,0)");

    /* 2. Reject invalid dims */
    ASSERT_TRUE(!bifrost_tex_swizzle_pica16(src, 4u, 8u, false, out5551), "Reject width < 8");
    ASSERT_TRUE(!bifrost_tex_swizzle_pica16(src, 12u, 8u, false, out5551), "Reject non-multiple-of-8 width");

    /* 3. Round-trip decode -> swizzle on Textured Gallery 4bpp & A3I5 textures */
    static BifrostTexMemory tm;
    uint8_t delta[4096];
    size_t dlen = bifrost_build_demo_tex_delta(delta, sizeof(delta));
    bifrost_tex_mem_init(&tm);
    ASSERT_TRUE(bifrost_tex_apply_delta(&tm, delta, dlen) > 0, "Gallery delta must apply");

    uint8_t rgba[16 * 16 * 4];
    uint16_t tiled[16 * 16];
    uint32_t p_4bpp = bifrost_tex_make_param(0x00000u, 16u, 16u, BIFROST_TEX_FMT_16COLOR, 0u);
    uint32_t p_a3i5 = bifrost_tex_make_param(0x02000u, 16u, 16u, BIFROST_TEX_FMT_A3I5, 0u);
    ASSERT_TRUE(bifrost_tex_decode_rgba8(&tm, p_4bpp, 0u, rgba, sizeof(rgba)), "Decode 4bpp");
    ASSERT_TRUE(bifrost_tex_swizzle_pica16(rgba, 16u, 16u, false, tiled), "Swizzle 4bpp RGBA5551");
    ASSERT_TRUE(bifrost_tex_decode_rgba8(&tm, p_a3i5, 0x00200u >> 4u, rgba, sizeof(rgba)), "Decode A3I5");
    ASSERT_TRUE(bifrost_tex_swizzle_pica16(rgba, 16u, 16u, true, tiled), "Swizzle A3I5 RGBA4");

    printf("  [PASS] PICA200 16-bit 8x8 Morton swizzler (RGBA5551, RGBA4, 4bpp & A3I5 round-trip)\n");
    return 0;
}

static bool always_yield_cb(void *user) {
    uint32_t *calls = (uint32_t *)user;
    (*calls)++;
    return true;
}

static int test_gx_sliced_equivalence(void) {
    static BifrostDlCache cache;
    bifrost_dl_cache_init(&cache);

    /* Upload two reusable DL slots */
    uint32_t dl_words[64];
    uint8_t pkt[256];
    for (uint16_t slot = 0u; slot < 2u; slot++) {
        BifrostGxWriter dw;
        bifrost_gxw_init(&dw, dl_words, 64);
        bifrost_gxw_color_rgb8(&dw, (uint8_t)(slot ? 64 : 255), (uint8_t)(slot ? 220 : 100), 80);
        bifrost_gxw_begin(&dw, GX_PRIM_TRIANGLES);
        bifrost_gxw_vtx16(&dw, -1.0f + slot * 0.5f, -1.0f, -2.0f);
        bifrost_gxw_vtx16(&dw,  1.0f + slot * 0.5f, -1.0f, -2.0f);
        bifrost_gxw_vtx16(&dw,  0.0f + slot * 0.5f,  1.0f, -2.0f);
        bifrost_gxw_end(&dw);
        bifrost_gxw_flush_pack(&dw);
        uint32_t bytes = (uint32_t)(dw.len * 4u);
        BifrostDlDefHeader h = { slot, 0u, bytes, 0u, (uint16_t)bytes, 0u };
        memcpy(pkt, &h, sizeof(h));
        memcpy(pkt + sizeof(h), dl_words, bytes);
        ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, pkt, sizeof(h) + bytes) == 1,
                    "Sliced test DL upload must succeed");
    }

    /* Build a frame mixing >140 inline commands (forces inline_cmds >= 64 yields),
     * projection switch, and multiple CALL_DL invocations */
    static uint32_t frame_words[1024];
    BifrostGxWriter fw;
    bifrost_gxw_init(&fw, frame_words, 1024);
    bifrost_gxw_mtx_mode(&fw, GX_MTX_MODE_PROJECTION);
    bifrost_gxw_mtx_identity(&fw);
    bifrost_gxw_mtx_mode(&fw, GX_MTX_MODE_POSITION);
    bifrost_gxw_mtx_identity(&fw);

    uint32_t id0 = 0u, id1 = 1u;
    bifrost_gxw_cmd(&fw, GX_CMD_BIFROST_CALL_DL, &id0, 1);

    for (int i = 0; i < 30; i++) {
        bifrost_gxw_color_rgb8(&fw, (uint8_t)(i * 8), 120, 200);
        bifrost_gxw_begin(&fw, GX_PRIM_TRIANGLES);
        bifrost_gxw_vtx16(&fw, -0.5f, -0.5f, -1.0f - (float)i * 0.01f);
        bifrost_gxw_vtx16(&fw,  0.5f, -0.5f, -1.0f - (float)i * 0.01f);
        bifrost_gxw_vtx16(&fw,  0.0f,  0.5f, -1.0f - (float)i * 0.01f);
        bifrost_gxw_end(&fw);
    }

    bifrost_gxw_mtx_mode(&fw, GX_MTX_MODE_PROJECTION);
    bifrost_gxw_mtx_perspective(&fw, 60.0f, 4.0f / 3.0f, 0.5f, 50.0f);
    bifrost_gxw_mtx_mode(&fw, GX_MTX_MODE_POSITION);
    bifrost_gxw_cmd(&fw, GX_CMD_BIFROST_CALL_DL, &id1, 1);
    bifrost_gxw_cmd(&fw, GX_CMD_BIFROST_CALL_DL, &id0, 1);
    bifrost_gxw_flush_pack(&fw);

    BifrostGxState gx_ref, gx_slc;
    static BifrostTriVertex tris_ref[256], tris_slc[256];
    static BifrostDrawBatch bat_ref[32], bat_slc[32];
    size_t nbat_ref = 0u;

    bifrost_gx_init(&gx_ref);
    bifrost_gx_reset_frame(&gx_ref);
    size_t nv_ref = bifrost_gx_execute_batched_cached(
        &gx_ref, frame_words, fw.len, &cache, tris_ref, 256, bat_ref, 32, &nbat_ref
    );

    bifrost_gx_init(&gx_slc);
    bifrost_gx_reset_frame(&gx_slc);
    BifrostGxSliceCursor cursor;
    memset(&cursor, 0, sizeof(cursor));
    uint32_t yield_calls = 0u;
    uint32_t slices = 0u;
    bool finished = false;
    while (!finished && slices < 100u) {
        finished = bifrost_gx_execute_batched_cached_sliced(
            &gx_slc, frame_words, fw.len, &cache, tris_slc, 256, bat_slc, 32,
            &cursor, always_yield_cb, &yield_calls
        );
        slices++;
    }

    ASSERT_TRUE(finished, "Sliced execution must complete");
    ASSERT_TRUE(slices >= 4u && yield_calls >= 3u, "Sliced execution must have yielded multiple times");
    ASSERT_TRUE(cursor.out_count == nv_ref, "Sliced vertex count must match unsliced");
    ASSERT_TRUE(cursor.batch_count == nbat_ref, "Sliced batch count must match unsliced");
    ASSERT_TRUE(memcmp(tris_ref, tris_slc, nv_ref * sizeof(BifrostTriVertex)) == 0,
                "Sliced vertices must match unsliced bit-for-bit");
    ASSERT_TRUE(memcmp(bat_ref, bat_slc, nbat_ref * sizeof(BifrostDrawBatch)) == 0,
                "Sliced batches must match unsliced bit-for-bit");

    printf("  [PASS] Resumable GX slicing parity (slices=%u, yields=%u, verts=%u, batches=%u)\n",
           (unsigned)slices, (unsigned)yield_calls, (unsigned)nv_ref, (unsigned)nbat_ref);
    return 0;
}

static int test_sliced_safety_net(void) {
    /* 1. Mid-CALL_DL slicing + mid-slice DL_DEF pool compaction & pinned-slot protection */
    static BifrostDlCache cache;
    bifrost_dl_cache_init(&cache);

    static uint32_t big_dl_words[1024];
    BifrostGxWriter dw;
    bifrost_gxw_init(&dw, big_dl_words, 1024);
    for (int i = 0; i < 40; i++) {
        bifrost_gxw_color_rgb8(&dw, (uint8_t)(i * 6), 180, (uint8_t)(255 - i * 5));
        bifrost_gxw_begin(&dw, GX_PRIM_TRIANGLES);
        bifrost_gxw_vtx16(&dw, -0.8f, -0.6f, -2.0f - (float)i * 0.02f);
        bifrost_gxw_vtx16(&dw,  0.8f, -0.6f, -2.0f - (float)i * 0.02f);
        bifrost_gxw_vtx16(&dw,  0.0f,  0.7f, -2.0f - (float)i * 0.02f);
        bifrost_gxw_end(&dw);
    }
    bifrost_gxw_flush_pack(&dw);
    uint32_t target_bytes = (uint32_t)(dw.len * 4u);

    static uint8_t dl_pkt[sizeof(BifrostDlDefHeader) + BIFROST_DL_MAX_BYTES];
    static uint32_t filler_words[BIFROST_DL_MAX_BYTES / 4u];
    memset(filler_words, 0x33, sizeof(filler_words));

    /* Upload slot 0 (32 KB filler) BEFORE slot 5 (our active CALL_DL mesh), then fill
     * slots 1..11 so uploading slot 20 during a mid-CALL_DL pause forces LRU eviction
     * of slot 0 and memmove-compacts slot 5 down by 32 KB while cursor.depth == 1! */
    BifrostDlDefHeader h0 = { 0u, 0u, BIFROST_DL_MAX_BYTES, 0u, (uint16_t)BIFROST_DL_MAX_BYTES, 0u };
    memcpy(dl_pkt, &h0, sizeof(h0));
    memcpy(dl_pkt + sizeof(h0), filler_words, BIFROST_DL_MAX_BYTES);
    ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, dl_pkt, sizeof(dl_pkt)) == 1, "Upload slot 0 filler");

    BifrostDlDefHeader h5 = { 5u, 0u, target_bytes, 0u, (uint16_t)target_bytes, 0u };
    memcpy(dl_pkt, &h5, sizeof(h5));
    memcpy(dl_pkt + sizeof(h5), big_dl_words, target_bytes);
    ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, dl_pkt, sizeof(h5) + target_bytes) == 1, "Upload slot 5 mesh");
    uint32_t orig_slot5_off = cache.slots[5].offset;
    ASSERT_TRUE(orig_slot5_off == BIFROST_DL_MAX_BYTES, "Slot 5 starts after slot 0");

    for (uint16_t s = 1u; s <= 11u; s++) {
        if (s == 5u) continue;
        BifrostDlDefHeader hf = { s, 0u, BIFROST_DL_MAX_BYTES, 0u, (uint16_t)BIFROST_DL_MAX_BYTES, 0u };
        memcpy(dl_pkt, &hf, sizeof(hf));
        memcpy(dl_pkt + sizeof(hf), filler_words, BIFROST_DL_MAX_BYTES);
        ASSERT_TRUE(bifrost_dl_cache_apply_packet(&cache, dl_pkt, sizeof(dl_pkt)) == 1, "Upload filler slot");
    }

    uint32_t top_words[16];
    BifrostGxWriter tw;
    bifrost_gxw_init(&tw, top_words, 16);
    bifrost_gxw_mtx_mode(&tw, GX_MTX_MODE_POSITION);
    bifrost_gxw_mtx_identity(&tw);
    uint32_t call5 = 5u;
    bifrost_gxw_cmd(&tw, GX_CMD_BIFROST_CALL_DL, &call5, 1u);
    bifrost_gxw_flush_pack(&tw);

    BifrostGxState gx_ref, gx_slc;
    static BifrostTriVertex v_ref[256], v_slc[256];
    static BifrostDrawBatch b_ref[64], b_slc[64];
    size_t nb_ref = 0u;

    bifrost_gx_init(&gx_ref);
    bifrost_gx_reset_frame(&gx_ref);
    size_t nv_ref = bifrost_gx_execute_batched_cached(
        &gx_ref, top_words, tw.len, &cache, v_ref, 256, b_ref, 64, &nb_ref
    );
    ASSERT_TRUE(nv_ref == 120u, "Slot 5 must emit 40 triangles (120 verts)");

    bifrost_gx_init(&gx_slc);
    bifrost_gx_reset_frame(&gx_slc);
    BifrostGxSliceCursor cur;
    memset(&cur, 0, sizeof(cur));
    uint32_t ycalls = 0u;
    bool done = bifrost_gx_execute_batched_cached_sliced(
        &gx_slc, top_words, tw.len, &cache, v_slc, 256, b_slc, 64, &cur, always_yield_cb, &ycalls
    );
    ASSERT_TRUE(!done && cur.depth == 1u && cur.stack[1].dl_id == 5u,
                "Slicer must yield mid-CALL_DL at depth == 1 inside large mesh");

    /* Trigger DL_DEF eviction + memmove compaction via bifrost_dl_cache_apply_step while paused! */
    static uint8_t multi_dl_pkt[2 * (sizeof(BifrostDlDefHeader) + BIFROST_DL_MAX_BYTES)];
    BifrostDlDefHeader h_overwrite5 = { 5u, 0u, 32u, 0u, 32u, 0u }; /* Must be ignored because 5 is pinned! */
    BifrostDlDefHeader h20 = { 20u, 0u, BIFROST_DL_MAX_BYTES, 0u, (uint16_t)BIFROST_DL_MAX_BYTES, 0u };
    size_t mlen = 0u;
    memcpy(multi_dl_pkt + mlen, &h_overwrite5, sizeof(h_overwrite5)); mlen += sizeof(h_overwrite5);
    memcpy(multi_dl_pkt + mlen, filler_words, 32u);                   mlen += 32u;
    memcpy(multi_dl_pkt + mlen, &h20, sizeof(h20));                   mlen += sizeof(h20);
    memcpy(multi_dl_pkt + mlen, filler_words, BIFROST_DL_MAX_BYTES);  mlen += BIFROST_DL_MAX_BYTES;

    size_t dl_cur = 0u;
    int steps = 0;
    while (dl_cur < mlen) {
        int rc = bifrost_dl_cache_apply_step(&cache, multi_dl_pkt, mlen, &dl_cur, 5u);
        ASSERT_TRUE(rc > 0, "bifrost_dl_cache_apply_step must succeed");
        steps++;
    }
    ASSERT_TRUE(steps == 2, "Must step through both DL_DEF records one by one");
    ASSERT_TRUE(cache.slots[5].ready && cache.slots[5].total_bytes == target_bytes,
                "Pinned slot 5 must remain intact and ready");
    ASSERT_TRUE(cache.slots[5].offset < orig_slot5_off,
                "Compaction must have memmove-shifted slot 5 to a lower pool offset");

    uint32_t inner_slices = 1u;
    while (!done && inner_slices < 50u) {
        done = bifrost_gx_execute_batched_cached_sliced(
            &gx_slc, top_words, tw.len, &cache, v_slc, 256, b_slc, 64, &cur, always_yield_cb, &ycalls
        );
        inner_slices++;
    }
    ASSERT_TRUE(done && inner_slices >= 4u, "Mid-CALL_DL sliced execution must finish across multiple slices");
    ASSERT_TRUE(cur.out_count == nv_ref && cur.batch_count == nb_ref, "Mid-CALL_DL count parity after compaction");
    ASSERT_TRUE(memcmp(v_ref, v_slc, nv_ref * sizeof(BifrostTriVertex)) == 0,
                "Mid-CALL_DL vertices must match bit-for-bit even after pool memmove compaction");
    ASSERT_TRUE(memcmp(b_ref, b_slc, nb_ref * sizeof(BifrostDrawBatch)) == 0,
                "Mid-CALL_DL batches must match bit-for-bit even after pool memmove compaction");

    /* 2. Stepped TEX_DELTA + 8-row-band decode & swizzle parity across all 7 DS texture formats */
    static BifrostTexMemory tm_full, tm_step;
    bifrost_tex_mem_init(&tm_full);
    bifrost_tex_mem_init(&tm_step);
    for (size_t i = 0u; i < 0x30000u; i++) {
        uint8_t v = (uint8_t)((i * 97u + 31u) & 0xFFu);
        tm_full.tex_vram[i] = v;
    }
    for (size_t i = 0u; i < 4096u; i++) {
        uint8_t v = (uint8_t)((i * 53u + 0x81u) & 0xFFu);
        tm_full.pltt_vram[i] = v;
    }
    /* Test bifrost_tex_apply_delta_step chunk-by-chunk parity */
    static uint8_t tex_delta[16384];
    size_t td_len = 0u;
    td_len = bifrost_tex_delta_append(tex_delta, sizeof(tex_delta), td_len, BIFROST_TEX_BANK_PLTT, 0u, tm_full.pltt_vram, 4096u, 0u);
    td_len = bifrost_tex_delta_append(tex_delta, sizeof(tex_delta), td_len, BIFROST_TEX_BANK_VRAM, 0u, tm_full.tex_vram, 4096u, 0u);
    td_len = bifrost_tex_delta_append(tex_delta, sizeof(tex_delta), td_len, BIFROST_TEX_BANK_VRAM, 0x20000u, tm_full.tex_vram + 0x20000u, 4096u, 0u);
    ASSERT_TRUE(td_len > 12000u, "Build 3-chunk TEX_DELTA");

    size_t td_cur = 0u;
    int td_chunks = 0;
    while (td_cur < td_len) {
        int rc = bifrost_tex_apply_delta_step(&tm_step, tex_delta, td_len, &td_cur);
        ASSERT_TRUE(rc == 1, "bifrost_tex_apply_delta_step must apply 1 chunk per call");
        td_chunks++;
    }
    ASSERT_TRUE(td_chunks == 3, "Must step through all 3 TEX_DELTA chunks");
    ASSERT_TRUE(memcmp(tm_step.pltt_vram, tm_full.pltt_vram, 4096u) == 0 &&
                memcmp(tm_step.tex_vram, tm_full.tex_vram, 4096u) == 0 &&
                memcmp(tm_step.tex_vram + 0x20000u, tm_full.tex_vram + 0x20000u, 4096u) == 0,
                "Stepped TEX_DELTA VRAM contents must match exact source blocks");

    static const uint32_t k_fmts[7] = {
        BIFROST_TEX_FMT_A3I5,
        BIFROST_TEX_FMT_4COLOR,
        BIFROST_TEX_FMT_16COLOR,
        BIFROST_TEX_FMT_256COLOR,
        BIFROST_TEX_FMT_4X4,
        BIFROST_TEX_FMT_A5I3,
        BIFROST_TEX_FMT_DIRECT16
    };
    uint8_t full_rgba[32 * 32 * 4];
    uint8_t band_rgba[32 * 8 * 4];
    uint16_t full_swiz[32 * 32];
    uint16_t band_swiz[32 * 32];

    for (size_t fi = 0u; fi < 7u; fi++) {
        uint32_t fmt = k_fmts[fi];
        bool use_rgba4 = (fmt == BIFROST_TEX_FMT_A3I5 || fmt == BIFROST_TEX_FMT_A5I3);
        uint32_t param = bifrost_tex_make_param(0u, 32u, 32u, fmt, BIFROST_TEX_FLAG_COLOR0_TRANSP);
        ASSERT_TRUE(bifrost_tex_decode_rgba8(&tm_step, param, 0u, full_rgba, sizeof(full_rgba)),
                    "Full 32x32 decode must succeed");
        ASSERT_TRUE(bifrost_tex_swizzle_pica16(full_rgba, 32u, 32u, use_rgba4, full_swiz),
                    "Full 32x32 swizzle must succeed");

        memset(band_swiz, 0, sizeof(band_swiz));
        for (uint32_t y0 = 0u; y0 < 32u; y0 += 8u) {
            ASSERT_TRUE(bifrost_tex_decode_rgba8_rows(&tm_step, param, 0u, y0, 8u, band_rgba, sizeof(band_rgba)),
                        "8-row band decode must succeed");
            uint32_t ty = (32u - 8u - y0) >> 3u;
            uint16_t *dst_band = band_swiz + ty * (32u * 8u);
            ASSERT_TRUE(bifrost_tex_swizzle_pica16(band_rgba, 32u, 8u, use_rgba4, dst_band),
                        "8-row band swizzle must succeed");
        }
        ASSERT_TRUE(memcmp(full_swiz, band_swiz, sizeof(full_swiz)) == 0,
                    "8-row band decode+swizzle must match full-texture decode+swizzle bit-for-bit across all 7 formats");
    }

    printf("  [PASS] Cooperative safety net (mid-CALL_DL compaction safety, stepped deltas, 7-format 8-row band swizzle)\n");
    return 0;
}

static int test_stage_d3a_hotpath_parity(void) {
    ASSERT_TRUE(sizeof(BifrostGxState) <= 8192u, "BifrostGxState must fit inside 8 KB ARM11 WRAM slot");

    /* 1. Specialized MTX_SCALE, MTX_TRANS, MTX_MULT_4x3, MTX_MULT_3x3, MTX_LOAD_4x3
     *    tested on non-trivial transforms + TEXTURE matrix mode 1 live refresh */
    static uint32_t words[1024];
    BifrostGxWriter w;
    bifrost_gxw_init(&w, words, 1024);

    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_PROJECTION);
    bifrost_gxw_mtx_perspective(&w, 60.0f, 4.0f / 3.0f, 0.25f, 64.0f);
    /* Non-trivial scale/trans on Projection (checks col 3 / row 3 of non-affine 4x4!) */
    bifrost_gxw_mtx_scale(&w, 1.5f, 0.5f, 1.0f);
    bifrost_gxw_mtx_trans(&w, 0.25f, -0.5f, 0.0f);

    /* TEXTURE mode 1: set TEXCOORD BEFORE modifying tex_curr via SCALE/TRANS/MULT_3x3 */
    uint32_t tp_m1 = bifrost_tex_make_param(0u, 32u, 32u, BIFROST_TEX_FMT_16COLOR, (1u << 30u));
    bifrost_gxw_teximage_param(&w, tp_m1);
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_TEXTURE);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_texcoord(&w, 4.0f, 8.0f);
    bifrost_gxw_mtx_trans(&w, 2.0f, 4.0f, 0.0f);
    bifrost_gxw_mtx_scale(&w, 2.0f, 0.5f, 1.0f);
    /* Expected mode-1 UV: raw(4,8) * diag(2,0.5) + trans(2,4) = (10, 8) -> /32 = (0.3125, 0.25) */

    /* POS_VECTOR: LOAD_4x3 + MULT_4x3 + MULT_3x3 + SCALE + TRANS + lazy multi-light */
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_POS_VECTOR);
    int32_t load43[12] = {
        BIFROST_FLOAT_TO_FX32(1.0f), BIFROST_FLOAT_TO_FX32(0.0f), BIFROST_FLOAT_TO_FX32(0.0f),
        BIFROST_FLOAT_TO_FX32(0.0f), BIFROST_FLOAT_TO_FX32(1.0f), BIFROST_FLOAT_TO_FX32(0.0f),
        BIFROST_FLOAT_TO_FX32(0.0f), BIFROST_FLOAT_TO_FX32(0.0f), BIFROST_FLOAT_TO_FX32(1.0f),
        BIFROST_FLOAT_TO_FX32(1.0f), BIFROST_FLOAT_TO_FX32(2.0f), BIFROST_FLOAT_TO_FX32(-4.0f)
    };
    bifrost_gxw_cmd(&w, GX_CMD_MTX_LOAD_4x3, (const uint32_t *)load43, 12);

    /* Set Light 0 (-Z, pure red) and Light 2 (-X, pure blue) in identity view space */
    bifrost_gxw_light_vector(&w, 0u, 0.0f, 0.0f, -1.0f);
    bifrost_gxw_light_color(&w, 0u, 0x001Fu); /* red */
    bifrost_gxw_light_vector(&w, 2u, -1.0f, 0.0f, 0.0f);
    bifrost_gxw_light_color(&w, 2u, 0x7C00u); /* blue */

    /* Rotate +90 deg Y via MULT_4x3 (with local trans (0.5, 0, 0)):
     * row 0 = (0, 0, -1), row 1 = (0, 1, 0), row 2 = (1, 0, 0), row 3 = (0.5, 0, 0) */
    int32_t mult43[12] = {
        BIFROST_FLOAT_TO_FX32(0.0f), BIFROST_FLOAT_TO_FX32(0.0f), BIFROST_FLOAT_TO_FX32(-1.0f),
        BIFROST_FLOAT_TO_FX32(0.0f), BIFROST_FLOAT_TO_FX32(1.0f), BIFROST_FLOAT_TO_FX32(0.0f),
        BIFROST_FLOAT_TO_FX32(1.0f), BIFROST_FLOAT_TO_FX32(0.0f), BIFROST_FLOAT_TO_FX32(0.0f),
        BIFROST_FLOAT_TO_FX32(0.5f), BIFROST_FLOAT_TO_FX32(0.0f), BIFROST_FLOAT_TO_FX32(0.0f)
    };
    bifrost_gxw_cmd(&w, GX_CMD_MTX_MULT_4x3, (const uint32_t *)mult43, 12);

    /* Diffuse-only material (mat_spe == 0, mat_amb == dark green, mat_emi == 0) */
    bifrost_gxw_dif_amb(&w, 0x7FFFu, 0x0100u, false); /* amb G = 8/31 */
    bifrost_gxw_spe_emi(&w, 0x0000u, 0x0000u, false);

    /* Enable Light 0 only first -> local normal (-1, 0, 0) rotates to (0, 0, +1), faces Light 0 */
    bifrost_gxw_polygon_attr(&w, (31u << GX_POLYATTR_ALPHA_SHIFT) | GX_POLYATTR_FRONT | GX_POLYATTR_BACK | 0x01u);
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    bifrost_gxw_normal(&w, -1.0f, 0.0f, 0.0f);
    bifrost_gxw_vtx16(&w, 1.0f, 0.0f, 0.0f); /* (1,0,0)*rotY(+90)+(0.5,0,0) + (1,2,-4) = (1.5, 2.0, -5.0) */
    bifrost_gxw_vtx16(&w, 0.0f, 1.0f, 0.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 0.0f, 1.0f);
    bifrost_gxw_end(&w);

    /* Switch to Light 2 only (bit 2, previously unbaked!) + specular with non-zero shininess[0] */
    uint8_t shine[128];
    memset(shine, 64, sizeof(shine)); /* non-zero shininess[0] = 64/255 */
    bifrost_gxw_shininess(&w, shine);
    bifrost_gxw_spe_emi(&w, 0x7FFFu, 0x0000u, true);
    bifrost_gxw_polygon_attr(&w, (31u << GX_POLYATTR_ALPHA_SHIFT) | GX_POLYATTR_FRONT | GX_POLYATTR_BACK | 0x04u);
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    /* Local normal (0, 0, +1) rotates to (+1, 0, 0), facing Light 2 (-1, 0, 0) -> blue=255 */
    bifrost_gxw_normal(&w, 0.0f, 0.0f, 1.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 0.0f, 0.0f);
    /* Local normal (0, 0, -1) rotates to (-1, 0, 0), back-facing Light 2 -> diff=0, spec_dot=0 -> shininess[0]=64! */
    bifrost_gxw_normal(&w, 0.0f, 0.0f, -1.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 1.0f, 0.0f);
    bifrost_gxw_vtx16(&w, 1.0f, 0.0f, 0.0f);
    bifrost_gxw_end(&w);

    /* Light mask = 0 with non-zero emission */
    bifrost_gxw_spe_emi(&w, 0x0000u, 0x03E0u, false); /* pure green emission */
    bifrost_gxw_polygon_attr(&w, (31u << GX_POLYATTR_ALPHA_SHIFT) | GX_POLYATTR_FRONT | GX_POLYATTR_BACK | 0x00u);
    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    bifrost_gxw_normal(&w, 0.0f, 1.0f, 0.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 0.0f, 0.0f);
    bifrost_gxw_vtx16(&w, 1.0f, 0.0f, 0.0f);
    bifrost_gxw_vtx16(&w, 0.0f, 1.0f, 0.0f);
    bifrost_gxw_end(&w);
    bifrost_gxw_flush_pack(&w);

    BifrostGxState gx;
    BifrostTriVertex tris[32];
    BifrostDrawBatch batches[8];
    size_t nbatches = 0u;
    bifrost_gx_init(&gx);
    size_t nv = bifrost_gx_execute_batched(&gx, words, w.len, tris, 32, batches, 8, &nbatches);
    ASSERT_TRUE(nv == 9u && nbatches == 3u, "Stage D.3a test must emit 3 tris in 3 batches");

    /* Check MULT_4x3 vertex transform */
    ASSERT_NEAR(tris[0].x,  1.5f, 0.005f, "MULT_4x3 vertex X");
    ASSERT_NEAR(tris[0].y,  2.0f, 0.005f, "MULT_4x3 vertex Y");
    ASSERT_NEAR(tris[0].z, -5.0f, 0.005f, "MULT_4x3 vertex Z");

    /* Check TEXTURE mode 1 refreshed after tex_curr SCALE/TRANS */
    ASSERT_NEAR(tris[0].u, 0.3125f, 0.002f, "Mode 1 UV refreshed after tex_curr SCALE/TRANS U");
    ASSERT_NEAR(tris[0].v, 0.25f,   0.002f, "Mode 1 UV refreshed after tex_curr SCALE/TRANS V");

    /* Check diffuse-only Light 0 (red = 255, green = 0 because red light has g=0) */
    ASSERT_TRUE(tris[0].r == 255u && tris[0].g == 0u && tris[0].b == 0u,
                "Diffuse-only lazy Light 0 color");

    /* Check Light 2 (unbaked until mask=0x04) + non-zero shininess[0]=64 on back-facing normal */
    ASSERT_TRUE(tris[3].r == 0u && tris[3].g == 0u && tris[3].b == 255u,
                "Lazy Light 2 front-facing blue");
    ASSERT_TRUE(tris[4].r == 0u && tris[4].g == 0u && tris[4].b == 64u,
                "Back-facing specular with non-zero shininess[0] must evaluate shininess[0]");

    /* Check light_mask=0 pure green emission */
    ASSERT_TRUE(tris[6].r == 0u && tris[6].g == 255u && tris[6].b == 0u,
                "Zero light_mask must still output mat_emi");

    /* Check non-affine Projection SCALE + TRANS (row 3 col 3 must remain valid!) */
    ASSERT_NEAR(gx.proj_curr.m[15], 0.0f, 0.001f, "Perspective proj m[15] after SCALE+TRANS");
    ASSERT_NEAR(gx.proj_curr.m[11], -1.0f, 0.001f, "Perspective proj m[11] preserved after SCALE+TRANS");

    printf("  [PASS] Stage D.3a hot-path parity (specialized MTX, lazy lighting, shininess[0], mode-1 refresh, state=%u B)\n",
           (unsigned)sizeof(BifrostGxState));
    return 0;
}

int main(void) {
    printf("=== Project Bifrost Host Test Suite ===\n");
    if (test_vram_15bit_codec() != 0)              return 1;
    if (test_morton_rgba8_codec() != 0)            return 1;
    if (test_gxfifo_matrix_and_primitives() != 0)  return 1;
    if (test_end_to_end_demo_pipeline() != 0)      return 1;
    if (test_bundle_and_tex_delta_and_formats() != 0) return 1;
    if (test_lighting_and_polygon_attr() != 0)     return 1;
    if (test_commercial_gx_features() != 0)        return 1;
    if (test_dl_cache_and_call_dl() != 0)          return 1;
    if (test_pica16_morton_swizzle() != 0)         return 1;
    if (test_gx_sliced_equivalence() != 0)         return 1;
    if (test_sliced_safety_net() != 0)             return 1;
    if (test_stage_d3a_hotpath_parity() != 0)      return 1;
    printf("=== ALL HOST TESTS PASSED ===\n");
    return 0;
}
