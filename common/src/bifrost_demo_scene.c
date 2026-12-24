#include "bifrost_demo_scene.h"
#include "bifrost_texture.h"

/* Demo texture VRAM & Palette layout used by BIFROST_SCENE_TEXTURED_GALLERY */
#define DEMO_TEX_4BPP_VRAM     0x00000u
#define DEMO_TEX_4BPP_PLTT     0x00000u
#define DEMO_TEX_4X4_VRAM      0x01000u
#define DEMO_TEX_4X4_IDX_VRAM  0x20800u /* Slot 1 index for 0x01000: 0x20000 + (0x1000>>1) */
#define DEMO_TEX_4X4_PLTT      0x00100u
#define DEMO_TEX_A3I5_VRAM     0x02000u
#define DEMO_TEX_A3I5_PLTT     0x00200u
#define DEMO_TEX_A5I3_VRAM     0x02400u
#define DEMO_TEX_A5I3_PLTT     0x00300u
#define DEMO_TEX_2BPP_VRAM     0x02800u
#define DEMO_TEX_2BPP_PLTT     0x00400u /* pltt_base = 0x0080 (0x0080 << 3 = 0x0400) */
#define DEMO_TEX_DIRECT_VRAM   0x02C00u
#define DEMO_TEX_8BPP_VRAM     0x03000u
#define DEMO_TEX_8BPP_PLTT     0x00500u

static inline uint16_t pack_bgr555(uint8_t r8, uint8_t g8, uint8_t b8) {
    return (uint16_t)((uint16_t)(r8 >> 3u) |
                      ((uint16_t)(g8 >> 3u) << 5u) |
                      ((uint16_t)(b8 >> 3u) << 10u));
}

static inline void store_le16(uint8_t *dst, uint16_t val) {
    dst[0] = (uint8_t)(val & 0xFFu);
    dst[1] = (uint8_t)((val >> 8u) & 0xFFu);
}

typedef struct {
    float x, y, z;
    uint8_t r, g, b;
} DemoQuadVert;

static const DemoQuadVert s_cube_quads[24] = {
    /* Front (+Z, Red) */
    { -0.85f, -0.85f,  0.85f, 255,  40,  40 },
    {  0.85f, -0.85f,  0.85f, 255,  40,  40 },
    {  0.85f,  0.85f,  0.85f, 255, 110, 110 },
    { -0.85f,  0.85f,  0.85f, 255, 110, 110 },
    /* Back (-Z, Green) */
    { -0.85f, -0.85f, -0.85f,  40, 235,  60 },
    { -0.85f,  0.85f, -0.85f, 110, 255, 130 },
    {  0.85f,  0.85f, -0.85f, 110, 255, 130 },
    {  0.85f, -0.85f, -0.85f,  40, 235,  60 },
    /* Top (+Y, Blue) */
    { -0.85f,  0.85f, -0.85f,  50, 100, 255 },
    { -0.85f,  0.85f,  0.85f, 110, 160, 255 },
    {  0.85f,  0.85f,  0.85f, 110, 160, 255 },
    {  0.85f,  0.85f, -0.85f,  50, 100, 255 },
    /* Bottom (-Y, Gold) */
    { -0.85f, -0.85f, -0.85f, 255, 215,  30 },
    {  0.85f, -0.85f, -0.85f, 255, 215,  30 },
    {  0.85f, -0.85f,  0.85f, 255, 245, 110 },
    { -0.85f, -0.85f,  0.85f, 255, 245, 110 },
    /* Right (+X, Cyan) */
    {  0.85f, -0.85f, -0.85f,  30, 235, 245 },
    {  0.85f,  0.85f, -0.85f, 120, 255, 255 },
    {  0.85f,  0.85f,  0.85f, 120, 255, 255 },
    {  0.85f, -0.85f,  0.85f,  30, 235, 245 },
    /* Left (-X, Magenta) */
    { -0.85f, -0.85f, -0.85f, 235,  45, 235 },
    { -0.85f, -0.85f,  0.85f, 255, 120, 255 },
    { -0.85f,  0.85f,  0.85f, 255, 120, 255 },
    { -0.85f,  0.85f, -0.85f, 235,  45, 235 }
};

static const DemoQuadVert s_pyramid_tris[12] = {
    {  0.0f,  1.0f,  0.0f, 255, 255, 255 },
    { -1.0f, -1.0f,  1.0f, 255,  80,  80 },
    {  1.0f, -1.0f,  1.0f, 255, 220,  60 },

    {  0.0f,  1.0f,  0.0f, 255, 255, 255 },
    {  1.0f, -1.0f,  1.0f, 255, 220,  60 },
    {  1.0f, -1.0f, -1.0f,  60, 240, 220 },

    {  0.0f,  1.0f,  0.0f, 255, 255, 255 },
    {  1.0f, -1.0f, -1.0f,  60, 240, 220 },
    { -1.0f, -1.0f, -1.0f, 180,  80, 255 },

    {  0.0f,  1.0f,  0.0f, 255, 255, 255 },
    { -1.0f, -1.0f, -1.0f, 180,  80, 255 },
    { -1.0f, -1.0f,  1.0f, 255,  80,  80 }
};

/* Pre-scaled mini pyramid (0.36x) to avoid per-instance MTX_SCALE in stress grid */
static const DemoQuadVert s_mini_pyramid_tris[12] = {
    {  0.0f,   0.36f,  0.0f,  255, 255, 255 },
    { -0.36f, -0.36f,  0.36f, 255,  80,  80 },
    {  0.36f, -0.36f,  0.36f, 255, 220,  60 },

    {  0.0f,   0.36f,  0.0f,  255, 255, 255 },
    {  0.36f, -0.36f,  0.36f, 255, 220,  60 },
    {  0.36f, -0.36f, -0.36f,  60, 240, 220 },

    {  0.0f,   0.36f,  0.0f,  255, 255, 255 },
    {  0.36f, -0.36f, -0.36f,  60, 240, 220 },
    { -0.36f, -0.36f, -0.36f, 180,  80, 255 },

    {  0.0f,   0.36f,  0.0f,  255, 255, 255 },
    { -0.36f, -0.36f, -0.36f, 180,  80, 255 },
    { -0.36f, -0.36f,  0.36f, 255,  80,  80 }
};

const char *bifrost_demo_scene_name(BifrostDemoSceneId scene_id) {
    switch (scene_id) {
        case BIFROST_SCENE_CUBE_PYRAMID:     return "Cube+Pyramid";
        case BIFROST_SCENE_STRESS_GRID:      return "3x3 Stress Grid";
        case BIFROST_SCENE_ASPECT_FRAMING:   return "Aspect Framing";
        case BIFROST_SCENE_TEXTURED_GALLERY: return "Textured Gallery";
        case BIFROST_SCENE_LIT_SHOWCASE:     return "Lit Showcase";
        default:                             return "Unknown";
    }
}

static void emit_marker_quad(BifrostGxWriter *w, float cx, float cy, float cz,
                             float half, uint8_t r, uint8_t g, uint8_t b) {
    bifrost_gxw_color_rgb8(w, r, g, b);
    bifrost_gxw_vtx16(w, cx - half, cy - half, cz);
    bifrost_gxw_vtx16(w, cx + half, cy - half, cz);
    bifrost_gxw_vtx16(w, cx + half, cy + half, cz);
    bifrost_gxw_vtx16(w, cx - half, cy + half, cz);
}

static void build_scene_cube_pyramid(BifrostGxWriter *w, float angle_deg) {
    bifrost_gxw_mtx_trans(w, 0.0f, 0.0f, -3.6f);

    /* Object A: Central Rotating Cube */
    bifrost_gxw_mtx_push(w);
    bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg, angle_deg, 0.0f);

    bifrost_gxw_begin(w, GX_PRIM_QUADS);
    for (int i = 0; i < 24; i++) {
        bifrost_gxw_color_rgb8(w, s_cube_quads[i].r, s_cube_quads[i].g, s_cube_quads[i].b);
        bifrost_gxw_vtx16(w, s_cube_quads[i].x, s_cube_quads[i].y, s_cube_quads[i].z);
    }
    bifrost_gxw_end(w);
    bifrost_gxw_mtx_pop(w, 1);

    /* Object B: Orbiting Satellite Pyramid */
    bifrost_gxw_mtx_push(w);
    bifrost_gxw_mtx_rot_xyz_deg(w, 0.0f, -angle_deg, 15.0f);
    bifrost_gxw_mtx_trans(w, 1.95f, 0.0f, 0.0f);
    bifrost_gxw_mtx_scale(w, 0.35f, 0.35f, 0.35f);
    bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg * 2.0f, angle_deg, 0.0f);

    bifrost_gxw_begin(w, GX_PRIM_TRIANGLES);
    for (int i = 0; i < 12; i++) {
        bifrost_gxw_color_rgb8(w, s_pyramid_tris[i].r, s_pyramid_tris[i].g, s_pyramid_tris[i].b);
        bifrost_gxw_vtx16(w, s_pyramid_tris[i].x, s_pyramid_tris[i].y, s_pyramid_tris[i].z);
    }
    bifrost_gxw_end(w);
    bifrost_gxw_mtx_pop(w, 1);
}

static void build_scene_stress_grid(BifrostGxWriter *w, float angle_deg) {
    /* 3x3 grid of rotating pyramids at staggered depths (9 * 4 = 36 tris = 108 verts) */
    for (int row = 0; row < 3; row++) {
        for (int col = 0; col < 3; col++) {
            float x = (float)(col - 1) * 1.45f;
            float y = (float)(row - 1) * 1.05f;
            float z = -4.2f - (float)((row + col) & 1) * 0.9f;
            float phase = (float)(row * 3 + col) * 40.0f;

            bifrost_gxw_mtx_push(w);
            bifrost_gxw_mtx_trans(w, x, y, z);
            bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg + phase, angle_deg * 2.0f + phase, 0.0f);

            bifrost_gxw_begin(w, GX_PRIM_TRIANGLES);
            for (int i = 0; i < 12; i++) {
                bifrost_gxw_color_rgb8(
                    w,
                    s_mini_pyramid_tris[i].r,
                    s_mini_pyramid_tris[i].g,
                    s_mini_pyramid_tris[i].b
                );
                bifrost_gxw_vtx16(
                    w,
                    s_mini_pyramid_tris[i].x,
                    s_mini_pyramid_tris[i].y,
                    s_mini_pyramid_tris[i].z
                );
            }
            bifrost_gxw_end(w);
            bifrost_gxw_mtx_pop(w, 1);
        }
    }
}

static void emit_textured_quad(
    BifrostGxWriter *w,
    float x, float y, float z,
    float half_w, float half_h,
    uint32_t tex_param, uint32_t pltt_base,
    float s_max, float t_max
) {
    bifrost_gxw_teximage_param(w, tex_param);
    bifrost_gxw_pltt_base(w, pltt_base);
    bifrost_gxw_begin(w, GX_PRIM_QUADS);
    bifrost_gxw_color_rgb8(w, 255, 255, 255);
    bifrost_gxw_texcoord(w, 0.0f,  t_max); bifrost_gxw_vtx16(w, x - half_w, y - half_h, z);
    bifrost_gxw_texcoord(w, s_max, t_max); bifrost_gxw_vtx16(w, x + half_w, y - half_h, z);
    bifrost_gxw_texcoord(w, s_max, 0.0f);  bifrost_gxw_vtx16(w, x + half_w, y + half_h, z);
    bifrost_gxw_texcoord(w, 0.0f,  0.0f);  bifrost_gxw_vtx16(w, x - half_w, y + half_h, z);
    bifrost_gxw_end(w);
}

static void build_scene_textured_gallery(BifrostGxWriter *w, float angle_deg) {
    /* 1. Center spinning cube with 16x16 4bpp repeating texture (2x2 tiling) */
    uint32_t p_4bpp = bifrost_tex_make_param(
        DEMO_TEX_4BPP_VRAM, 16u, 16u, BIFROST_TEX_FMT_16COLOR,
        BIFROST_TEX_FLAG_REPEAT_S | BIFROST_TEX_FLAG_REPEAT_T
    );

    bifrost_gxw_mtx_push(w);
    bifrost_gxw_mtx_trans(w, 0.0f, 0.0f, -3.9f);
    bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg, angle_deg, 0.0f);
    bifrost_gxw_teximage_param(w, p_4bpp);
    bifrost_gxw_pltt_base(w, DEMO_TEX_4BPP_PLTT >> 4u);

    bifrost_gxw_begin(w, GX_PRIM_QUADS);
    bifrost_gxw_color_rgb8(w, 255, 255, 255);
    for (int i = 0; i < 24; i++) {
        int corner = i & 3;
        float s = (corner == 1 || corner == 2) ? 32.0f : 0.0f;
        float t = (corner == 2 || corner == 3) ? 0.0f  : 32.0f;
        bifrost_gxw_texcoord(w, s, t);
        bifrost_gxw_vtx16(w, s_cube_quads[i].x * 0.72f, s_cube_quads[i].y * 0.72f, s_cube_quads[i].z * 0.72f);
    }
    bifrost_gxw_end(w);
    bifrost_gxw_mtx_pop(w, 1);

    /* 2. Surrounding gallery quads exercising every remaining DS texture format */
    const float gz = -4.0f;

    /* Top-left: 4COLOR 2bpp (pltt_base << 3 + color0 transparent) */
    uint32_t p_2bpp = bifrost_tex_make_param(
        DEMO_TEX_2BPP_VRAM, 16u, 16u, BIFROST_TEX_FMT_4COLOR,
        BIFROST_TEX_FLAG_COLOR0_TRANSP
    );
    emit_textured_quad(w, -2.15f,  1.15f, gz, 0.56f, 0.56f, p_2bpp, DEMO_TEX_2BPP_PLTT >> 3u, 16.0f, 16.0f);

    /* Mid-left: 4x4 compressed (modes 0, 1, 2, 3) */
    uint32_t p_4x4 = bifrost_tex_make_param(
        DEMO_TEX_4X4_VRAM, 16u, 16u, BIFROST_TEX_FMT_4X4, 0u
    );
    emit_textured_quad(w, -2.15f,  0.00f, gz, 0.56f, 0.56f, p_4x4, DEMO_TEX_4X4_PLTT >> 4u, 16.0f, 16.0f);

    /* Bottom-left: DIRECT16 ABGR1555 cutout */
    uint32_t p_dir = bifrost_tex_make_param(
        DEMO_TEX_DIRECT_VRAM, 16u, 16u, BIFROST_TEX_FMT_DIRECT16, 0u
    );
    emit_textured_quad(w, -2.15f, -1.15f, gz, 0.56f, 0.56f, p_dir, 0u, 16.0f, 16.0f);

    /* Top-right: A3I5 translucent badge */
    uint32_t p_a3i5 = bifrost_tex_make_param(
        DEMO_TEX_A3I5_VRAM, 16u, 16u, BIFROST_TEX_FMT_A3I5, 0u
    );
    emit_textured_quad(w,  2.15f,  1.15f, gz, 0.56f, 0.56f, p_a3i5, DEMO_TEX_A3I5_PLTT >> 4u, 16.0f, 16.0f);

    /* Mid-right: 256COLOR 8bpp spectrum (color0 transparent) */
    uint32_t p_8bpp = bifrost_tex_make_param(
        DEMO_TEX_8BPP_VRAM, 16u, 16u, BIFROST_TEX_FMT_256COLOR,
        BIFROST_TEX_FLAG_COLOR0_TRANSP
    );
    emit_textured_quad(w,  2.15f,  0.00f, gz, 0.56f, 0.56f, p_8bpp, DEMO_TEX_8BPP_PLTT >> 4u, 16.0f, 16.0f);

    /* Bottom-right: A5I3 smooth 5-bit alpha ramp */
    uint32_t p_a5i3 = bifrost_tex_make_param(
        DEMO_TEX_A5I3_VRAM, 16u, 16u, BIFROST_TEX_FMT_A5I3, 0u
    );
    emit_textured_quad(w,  2.15f, -1.15f, gz, 0.56f, 0.56f, p_a5i3, DEMO_TEX_A5I3_PLTT >> 4u, 16.0f, 16.0f);
}

size_t bifrost_build_demo_tex_delta(uint8_t *out_delta, size_t max_bytes) {
    if (!out_delta) return 0u;
    size_t off = 0u;

    /* 1. 16x16 4bpp (FMT 3): crisp Bifröst tiled rune/check pattern */
    {
        uint8_t pix[128];
        uint8_t pal[32];
        static const uint16_t k_pal[8] = {
            0x0000u, /* 0 unused */
            0x7C60u, /* 1 deep blue */
            0x7EC8u, /* 2 cyan */
            0x035Fu, /* 3 gold */
            0x7FFFu, /* 4 white */
            0x7C1Fu, /* 5 magenta */
            0x284Au, /* 6 slate */
            0x03E0u  /* 7 green */
        };
        for (int i = 0; i < 8; i++) store_le16(&pal[i * 2], k_pal[i]);
        for (int i = 8; i < 16; i++) store_le16(&pal[i * 2], 0x7FFFu);

        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x += 2) {
                uint8_t c0, c1;
                for (int k = 0; k < 2; k++) {
                    int px = x + k;
                    uint8_t c = ((px ^ y) & 4) ? 1u : 6u;
                    if (px == 0 || y == 0 || px == 15 || y == 15) c = 3u;
                    else if (px == y || (px + y) == 15) c = 2u;
                    else if (px >= 6 && px <= 9 && y >= 6 && y <= 9) c = 4u;
                    if (k == 0) c0 = c; else c1 = c;
                }
                pix[(y * 16 + x) >> 1] = (uint8_t)(c0 | (c1 << 4u));
            }
        }
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_VRAM, DEMO_TEX_4BPP_VRAM, pix, sizeof(pix), 0u);
        if (!off) return 0u;
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_PLTT, DEMO_TEX_4BPP_PLTT, pal, sizeof(pal), 0u);
        if (!off) return 0u;
    }

    /* 2. 16x16 4x4 compressed (FMT 5): exercises modes 0, 1, 2, 3 across quadrants */
    {
        uint8_t texels[64];
        uint8_t idx_tab[32];
        uint8_t pal[64];

        /* 4 palettes (each 8 bytes = 2 units of 4 bytes) */
        /* Mode 0 (top-left): red, yellow, blue, transparent */
        store_le16(&pal[0],  pack_bgr555(255,  50,  50));
        store_le16(&pal[2],  pack_bgr555(255, 220,  40));
        store_le16(&pal[4],  pack_bgr555( 50, 120, 255));
        store_le16(&pal[6],  0u);
        /* Mode 1 (top-right): green, cyan, half blend, transparent */
        store_le16(&pal[8],  pack_bgr555( 40, 240,  80));
        store_le16(&pal[10], pack_bgr555( 40, 220, 255));
        store_le16(&pal[12], 0u);
        store_le16(&pal[14], 0u);
        /* Mode 2 (bottom-left): 4 explicit purple->pink->white->navy colors */
        store_le16(&pal[16], pack_bgr555(120,  40, 220));
        store_le16(&pal[18], pack_bgr555(220,  60, 200));
        store_le16(&pal[20], pack_bgr555(255, 220, 255));
        store_le16(&pal[22], pack_bgr555( 30,  30,  90));
        /* Mode 3 (bottom-right): orange <-> teal 5:3 / 3:5 interpolation */
        store_le16(&pal[24], pack_bgr555(255, 130,  20));
        store_le16(&pal[26], pack_bgr555( 20, 210, 200));
        store_le16(&pal[28], 0u);
        store_le16(&pal[30], 0u);

        for (int by = 0; by < 4; by++) {
            for (int bx = 0; bx < 4; bx++) {
                int bi = by * 4 + bx;
                uint16_t mode = (uint16_t)((by >= 2 ? 2 : 0) | (bx >= 2 ? 1 : 0));
                uint16_t pal_off_4b = (uint16_t)(mode * 2u); /* 8 B per palette */
                store_le16(&idx_tab[bi * 2], (uint16_t)((mode << 14u) | pal_off_4b));
                texels[bi * 4 + 0] = 0xE4u; /* 0,1,2,3 */
                texels[bi * 4 + 1] = 0xB1u; /* 1,0,3,2 */
                texels[bi * 4 + 2] = 0x4Eu; /* 2,3,0,1 */
                texels[bi * 4 + 3] = 0x1Bu; /* 3,2,1,0 */
            }
        }
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_VRAM, DEMO_TEX_4X4_VRAM, texels, sizeof(texels), 0u);
        if (!off) return 0u;
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_VRAM, DEMO_TEX_4X4_IDX_VRAM, idx_tab, sizeof(idx_tab), 0u);
        if (!off) return 0u;
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_PLTT, DEMO_TEX_4X4_PLTT, pal, sizeof(pal), 0u);
        if (!off) return 0u;
    }

    /* 3. 16x16 A3I5 (FMT 1): translucent striped cyan/magenta badge */
    {
        uint8_t pix[256];
        uint8_t pal[64];
        for (int i = 0; i < 32; i++) {
            uint8_t r = (uint8_t)((i & 1) ? 255 : 40);
            uint8_t g = (uint8_t)(80 + i * 5);
            uint8_t b = (uint8_t)(255 - i * 4);
            store_le16(&pal[i * 2], pack_bgr555(r, g, b));
        }
        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x++) {
                uint8_t idx = (uint8_t)((x + y) & 31);
                uint8_t a3 = (uint8_t)((y >> 1) & 7); /* 0 at top -> 7 at bottom */
                pix[y * 16 + x] = (uint8_t)(idx | (a3 << 5u));
            }
        }
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_VRAM, DEMO_TEX_A3I5_VRAM, pix, sizeof(pix), 0u);
        if (!off) return 0u;
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_PLTT, DEMO_TEX_A3I5_PLTT, pal, sizeof(pal), 0u);
        if (!off) return 0u;
    }

    /* 4. 16x16 A5I3 (FMT 6): smooth 5-bit alpha fade ramp */
    {
        uint8_t pix[256];
        uint8_t pal[16];
        store_le16(&pal[0],  pack_bgr555(255, 190,  40));
        store_le16(&pal[2],  pack_bgr555(255, 120,  40));
        store_le16(&pal[4],  pack_bgr555(255,  70, 110));
        store_le16(&pal[6],  pack_bgr555(255, 255, 255));
        for (int i = 4; i < 8; i++) store_le16(&pal[i * 2], pack_bgr555(255, 220, 80));

        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x++) {
                uint8_t idx = (uint8_t)((y >> 2) & 3);
                uint8_t a5 = (uint8_t)((x * 31) / 15);
                pix[y * 16 + x] = (uint8_t)(idx | (a5 << 3u));
            }
        }
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_VRAM, DEMO_TEX_A5I3_VRAM, pix, sizeof(pix), 0u);
        if (!off) return 0u;
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_PLTT, DEMO_TEX_A5I3_PLTT, pal, sizeof(pal), 0u);
        if (!off) return 0u;
    }

    /* 5. 16x16 4COLOR 2bpp (FMT 2, pltt_base << 3, color0_transparent): diamond icon */
    {
        uint8_t pix[64];
        uint8_t pal[8];
        store_le16(&pal[0], 0x0000u); /* transparent */
        store_le16(&pal[2], pack_bgr555( 40, 240,  90));
        store_le16(&pal[4], pack_bgr555(255, 240,  50));
        store_le16(&pal[6], pack_bgr555(255, 255, 255));
        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x += 4) {
                uint8_t packed = 0u;
                for (int k = 0; k < 4; k++) {
                    int px = x + k;
                    int dist = (px > 7 ? px - 8 : 7 - px) + (y > 7 ? y - 8 : 7 - y);
                    uint8_t c = 0u;
                    if (dist <= 2) c = 3u;
                    else if (dist <= 5) c = 2u;
                    else if (dist <= 7) c = 1u;
                    packed |= (uint8_t)(c << (k * 2));
                }
                pix[(y * 16 + x) >> 2] = packed;
            }
        }
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_VRAM, DEMO_TEX_2BPP_VRAM, pix, sizeof(pix), 0u);
        if (!off) return 0u;
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_PLTT, DEMO_TEX_2BPP_PLTT, pal, sizeof(pal), 0u);
        if (!off) return 0u;
    }

    /* 6. 16x16 DIRECT16 (FMT 7): ABGR1555 checkerboard + transparent center diamond */
    {
        uint8_t pix[512];
        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x++) {
                int dist = (x > 7 ? x - 8 : 7 - x) + (y > 7 ? y - 8 : 7 - y);
                uint16_t c = 0u;
                if (dist > 2) {
                    uint8_t r = (uint8_t)(x * 16);
                    uint8_t g = (uint8_t)(y * 16);
                    uint8_t b = (uint8_t)(((x ^ y) & 2) ? 240 : 40);
                    c = (uint16_t)(0x8000u | pack_bgr555(r, g, b));
                }
                store_le16(&pix[(y * 16 + x) * 2], c);
            }
        }
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_VRAM, DEMO_TEX_DIRECT_VRAM, pix, sizeof(pix), 0u);
        if (!off) return 0u;
    }

    /* 7. 16x16 256COLOR 8bpp (FMT 4, color0_transparent): rainbow grid */
    {
        uint8_t pix[256];
        uint8_t pal[512];
        store_le16(&pal[0], 0x0000u);
        for (int i = 1; i < 256; i++) {
            uint8_t r = (uint8_t)((i * 16) & 255);
            uint8_t g = (uint8_t)(i & 240);
            uint8_t b = (uint8_t)(255 - ((r + g) >> 1));
            store_le16(&pal[i * 2], pack_bgr555(r, g, b));
        }
        for (int y = 0; y < 16; y++) {
            for (int x = 0; x < 16; x++) {
                if (x == 0 || y == 0 || x == 15 || y == 15) {
                    pix[y * 16 + x] = 0u; /* transparent border */
                } else {
                    pix[y * 16 + x] = (uint8_t)(y * 16 + x);
                }
            }
        }
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_VRAM, DEMO_TEX_8BPP_VRAM, pix, sizeof(pix), 0u);
        if (!off) return 0u;
        off = bifrost_tex_delta_append(out_delta, max_bytes, off, BIFROST_TEX_BANK_PLTT, DEMO_TEX_8BPP_PLTT, pal, sizeof(pal), 0u);
        if (!off) return 0u;
    }

    return off;
}

static void emit_lit_cube(BifrostGxWriter *w, float scale, bool with_uv, float uv_max) {
    static const float k_normals[6][3] = {
        {  0.0f,  0.0f,  1.0f }, /* Front  (+Z) */
        {  0.0f,  0.0f, -1.0f }, /* Back   (-Z) */
        {  0.0f,  1.0f,  0.0f }, /* Top    (+Y) */
        {  0.0f, -1.0f,  0.0f }, /* Bottom (-Y) */
        {  1.0f,  0.0f,  0.0f }, /* Right  (+X) */
        { -1.0f,  0.0f,  0.0f }  /* Left   (-X) */
    };
    bifrost_gxw_begin(w, GX_PRIM_QUADS);
    for (int f = 0; f < 6; f++) {
        bifrost_gxw_normal(w, k_normals[f][0], k_normals[f][1], k_normals[f][2]);
        for (int c = 0; c < 4; c++) {
            const DemoQuadVert *v = &s_cube_quads[f * 4 + c];
            if (with_uv) {
                float s = (c == 1 || c == 2) ? uv_max : 0.0f;
                float t = (c == 2 || c == 3) ? 0.0f   : uv_max;
                bifrost_gxw_texcoord(w, s, t);
            }
            bifrost_gxw_vtx16(w, v->x * scale, v->y * scale, v->z * scale);
        }
    }
    bifrost_gxw_end(w);
}

static void build_scene_lit_showcase(BifrostGxWriter *w, float angle_deg) {
    /* 1. Set two directional view-space lights with identity VECTOR matrix */
    bifrost_gxw_mtx_mode(w, GX_MTX_MODE_POS_VECTOR);
    bifrost_gxw_mtx_identity(w);

    /* Light 0: Warm key coming from upper-right-front */
    bifrost_gxw_light_vector(w, 0u, -0.55f, -0.60f, -0.58f);
    bifrost_gxw_light_color(w, 0u, pack_bgr555(255, 248, 224));

    /* Light 1: Cool cyan rim coming from lower-left-front */
    bifrost_gxw_light_vector(w, 1u,  0.78f,  0.35f, -0.52f);
    bifrost_gxw_light_color(w, 1u, pack_bgr555(64, 192, 255));

    /* Quartic specular ramp in DS SHININESS LUT */
    uint8_t shine[128];
    for (int i = 0; i < 128; i++) {
        uint32_t q = (uint32_t)(i * i) >> 7u; /* 0..127 */
        uint32_t v = (q * q) >> 6u;           /* 0..251 */
        shine[i] = (uint8_t)((v > 255u) ? 255u : v);
    }
    bifrost_gxw_shininess(w, shine);

    /* 2. Center: Lit & Textured 4bpp cube (back-face culled FRONT, Lights 0+1) */
    uint32_t p_4bpp = bifrost_tex_make_param(
        DEMO_TEX_4BPP_VRAM, 16u, 16u, BIFROST_TEX_FMT_16COLOR,
        BIFROST_TEX_FLAG_REPEAT_S | BIFROST_TEX_FLAG_REPEAT_T
    );
    bifrost_gxw_mtx_push(w);
    bifrost_gxw_mtx_trans(w, 0.0f, 0.0f, -3.9f);
    bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg, angle_deg, 0.0f);
    bifrost_gxw_teximage_param(w, p_4bpp);
    bifrost_gxw_pltt_base(w, DEMO_TEX_4BPP_PLTT >> 4u);
    bifrost_gxw_polygon_attr(w, (31u << GX_POLYATTR_ALPHA_SHIFT) | GX_POLYATTR_FRONT | 0x03u);
    bifrost_gxw_dif_amb(w, pack_bgr555(245, 245, 245), pack_bgr555(24, 30, 56), false);
    bifrost_gxw_spe_emi(w, pack_bgr555(255, 255, 255), pack_bgr555(8, 10, 18), true);
    emit_lit_cube(w, 0.78f, true, 32.0f);
    bifrost_gxw_mtx_pop(w, 1);

    /* 3. Left: Untextured glossy lit octahedron (pure DS per-vertex lighting) */
    static const float s_oct_v[6][3] = {
        {  0.0f,  0.95f,  0.0f }, /* 0: top */
        {  0.0f, -0.95f,  0.0f }, /* 1: bottom */
        {  0.80f, 0.0f,   0.0f }, /* 2: +X */
        { -0.80f, 0.0f,   0.0f }, /* 3: -X */
        {  0.0f,  0.0f,  0.80f }, /* 4: +Z */
        {  0.0f,  0.0f, -0.80f }  /* 5: -Z */
    };
    static const int s_oct_f[8][3] = {
        { 0, 4, 2 }, { 0, 2, 5 }, { 0, 5, 3 }, { 0, 3, 4 },
        { 1, 2, 4 }, { 1, 5, 2 }, { 1, 3, 5 }, { 1, 4, 3 }
    };
    static const float s_oct_n[8][3] = {
        {  0.577f,  0.577f,  0.577f }, {  0.577f,  0.577f, -0.577f },
        { -0.577f,  0.577f, -0.577f }, { -0.577f,  0.577f,  0.577f },
        {  0.577f, -0.577f,  0.577f }, {  0.577f, -0.577f, -0.577f },
        { -0.577f, -0.577f, -0.577f }, { -0.577f, -0.577f,  0.577f }
    };

    bifrost_gxw_mtx_push(w);
    bifrost_gxw_mtx_trans(w, -2.05f, 0.0f, -4.1f);
    bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg, -angle_deg, 0.0f);
    bifrost_gxw_teximage_param(w, 0u);
    bifrost_gxw_polygon_attr(w, (31u << GX_POLYATTR_ALPHA_SHIFT) | GX_POLYATTR_FRONT | 0x03u);
    bifrost_gxw_dif_amb(w, pack_bgr555(235, 195, 185), pack_bgr555(28, 22, 44), false);
    bifrost_gxw_spe_emi(w, pack_bgr555(255, 255, 255), pack_bgr555(10, 8, 16), true);
    bifrost_gxw_begin(w, GX_PRIM_TRIANGLES);
    for (int f = 0; f < 8; f++) {
        bifrost_gxw_normal(w, s_oct_n[f][0], s_oct_n[f][1], s_oct_n[f][2]);
        for (int k = 0; k < 3; k++) {
            const float *p = s_oct_v[s_oct_f[f][k]];
            bifrost_gxw_vtx16(w, p[0], p[1], p[2]);
        }
    }
    bifrost_gxw_end(w);
    bifrost_gxw_mtx_pop(w, 1);

    /* 4. Right-bottom: Translucent glass cube (alpha=14/31, depth-write OFF, FRONT|BACK) */
    bifrost_gxw_mtx_push(w);
    bifrost_gxw_mtx_trans(w, 2.05f, -0.50f, -4.1f);
    bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg, angle_deg, 15.0f);
    bifrost_gxw_teximage_param(w, 0u);
    bifrost_gxw_polygon_attr(w, (14u << GX_POLYATTR_ALPHA_SHIFT) | GX_POLYATTR_FRONT | GX_POLYATTR_BACK | 0x01u);
    bifrost_gxw_dif_amb(w, pack_bgr555(90, 235, 255), pack_bgr555(20, 60, 90), false);
    bifrost_gxw_spe_emi(w, pack_bgr555(220, 255, 255), pack_bgr555(16, 48, 64), true);
    emit_lit_cube(w, 0.58f, false, 0.0f);
    bifrost_gxw_mtx_pop(w, 1);

    /* 5. Right-top: DS hardware wireframe pyramid (alpha=0, FRONT|BACK) */
    bifrost_gxw_mtx_push(w);
    bifrost_gxw_mtx_trans(w, 2.05f, 0.85f, -4.1f);
    bifrost_gxw_mtx_rot_xyz_deg(w, 15.0f, -angle_deg * 2.0f, 0.0f);
    bifrost_gxw_teximage_param(w, 0u);
    bifrost_gxw_polygon_attr(w, (0u << GX_POLYATTR_ALPHA_SHIFT) | GX_POLYATTR_FRONT | GX_POLYATTR_BACK);
    bifrost_gxw_begin(w, GX_PRIM_TRIANGLES);
    bifrost_gxw_color_rgb8(w, 255, 220, 60);
    for (int i = 0; i < 12; i++) {
        bifrost_gxw_vtx16(
            w,
            s_mini_pyramid_tris[i].x * 1.35f,
            s_mini_pyramid_tris[i].y * 1.35f,
            s_mini_pyramid_tris[i].z * 1.35f
        );
    }
    bifrost_gxw_end(w);
    bifrost_gxw_mtx_pop(w, 1);
}

static void build_scene_aspect_framing(BifrostGxWriter *w, float angle_deg) {
    /*
     * At FOV=60 deg, z=-4.0:
     *   half_h = 4.0 * tan(30 deg) = 2.3094
     *   4:3  half_w = 3.0792  (green/cyan markers inside 320x240 edge)
     *   15:9 half_w = 3.8490  (yellow/magenta markers in 400x240 wings)
     */
    const float cz = -4.0f;
    const float wx_43  = 2.86f;
    const float wx_159 = 3.60f;
    const float wy     = 2.08f;
    const float half   = 0.16f;

    bifrost_gxw_begin(w, GX_PRIM_QUADS);
    /* 4:3 inner corners (Green) */
    emit_marker_quad(w, -wx_43,  wy, cz, half,  40, 255,  80);
    emit_marker_quad(w,  wx_43,  wy, cz, half,  40, 255,  80);
    emit_marker_quad(w, -wx_43, -wy, cz, half,  40, 255,  80);
    emit_marker_quad(w,  wx_43, -wy, cz, half,  40, 255,  80);
    /* 15:9 widescreen outer corners (Amber/Yellow) */
    emit_marker_quad(w, -wx_159,  wy, cz, half, 255, 210,  30);
    emit_marker_quad(w,  wx_159,  wy, cz, half, 255, 210,  30);
    emit_marker_quad(w, -wx_159, -wy, cz, half, 255, 210,  30);
    emit_marker_quad(w,  wx_159, -wy, cz, half, 255, 210,  30);
    bifrost_gxw_end(w);

    /* Center spinning reference cube */
    bifrost_gxw_mtx_push(w);
    bifrost_gxw_mtx_trans(w, 0.0f, 0.0f, -4.0f);
    bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg, angle_deg, 0.0f);

    bifrost_gxw_begin(w, GX_PRIM_QUADS);
    for (int i = 0; i < 24; i++) {
        bifrost_gxw_color_rgb8(w, s_cube_quads[i].r, s_cube_quads[i].g, s_cube_quads[i].b);
        bifrost_gxw_vtx16(w, s_cube_quads[i].x, s_cube_quads[i].y, s_cube_quads[i].z);
    }
    bifrost_gxw_end(w);
    bifrost_gxw_mtx_pop(w, 1);
}

size_t bifrost_build_demo_scene(
    uint32_t *out_words,
    size_t max_words,
    BifrostDemoSceneId scene_id,
    float angle_deg
) {
    BifrostGxWriter w;
    bifrost_gxw_init(&w, out_words, max_words);

    /* 1. Standard DS 4:3 (256/192) Projection Matrix */
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_PROJECTION);
    bifrost_gxw_mtx_perspective(&w, 60.0f, 256.0f / 192.0f, 0.1f, 40.0f);

    /* 2. Camera root in Position (ModelView) mode */
    bifrost_gxw_mtx_mode(&w, GX_MTX_MODE_POSITION);
    bifrost_gxw_mtx_identity(&w);
    bifrost_gxw_polygon_attr(&w, (31u << 16) | (3u << 6)); /* Alpha 31, render front+back */

    switch (scene_id) {
        case BIFROST_SCENE_STRESS_GRID:
            bifrost_gxw_teximage_param(&w, 0u);
            build_scene_stress_grid(&w, angle_deg);
            break;
        case BIFROST_SCENE_ASPECT_FRAMING:
            bifrost_gxw_teximage_param(&w, 0u);
            build_scene_aspect_framing(&w, angle_deg);
            break;
        case BIFROST_SCENE_TEXTURED_GALLERY:
            build_scene_textured_gallery(&w, angle_deg);
            break;
        case BIFROST_SCENE_LIT_SHOWCASE:
            build_scene_lit_showcase(&w, angle_deg);
            break;
        case BIFROST_SCENE_CUBE_PYRAMID:
        default:
            bifrost_gxw_teximage_param(&w, 0u);
            build_scene_cube_pyramid(&w, angle_deg);
            break;
    }

    bifrost_gxw_swap_buffers(&w, 0u);
    return w.len;
}

size_t bifrost_build_demo_gxfifo_frame(
    uint32_t *out_words,
    size_t max_words,
    float angle_deg
) {
    return bifrost_build_demo_scene(out_words, max_words, BIFROST_SCENE_CUBE_PYRAMID, angle_deg);
}
