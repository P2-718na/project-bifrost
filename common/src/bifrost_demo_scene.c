#include "bifrost_demo_scene.h"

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
        case BIFROST_SCENE_CUBE_PYRAMID:   return "Cube+Pyramid";
        case BIFROST_SCENE_STRESS_GRID:    return "3x3 Stress Grid";
        case BIFROST_SCENE_ASPECT_FRAMING: return "Aspect Framing";
        default:                           return "Unknown";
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
    bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg, angle_deg * 0.75f, 0.0f);

    bifrost_gxw_begin(w, GX_PRIM_QUADS);
    for (int i = 0; i < 24; i++) {
        bifrost_gxw_color_rgb8(w, s_cube_quads[i].r, s_cube_quads[i].g, s_cube_quads[i].b);
        bifrost_gxw_vtx16(w, s_cube_quads[i].x, s_cube_quads[i].y, s_cube_quads[i].z);
    }
    bifrost_gxw_end(w);
    bifrost_gxw_mtx_pop(w, 1);

    /* Object B: Orbiting Satellite Pyramid */
    bifrost_gxw_mtx_push(w);
    bifrost_gxw_mtx_rot_xyz_deg(w, 0.0f, -angle_deg * 1.4f, 15.0f);
    bifrost_gxw_mtx_trans(w, 1.95f, 0.0f, 0.0f);
    bifrost_gxw_mtx_scale(w, 0.35f, 0.35f, 0.35f);
    bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg * 2.0f, angle_deg * 1.5f, 0.0f);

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
            float spin = angle_deg * 1.3f + (float)(row * 3 + col) * 40.0f;

            bifrost_gxw_mtx_push(w);
            bifrost_gxw_mtx_trans(w, x, y, z);
            bifrost_gxw_mtx_rot_xyz_deg(w, spin * 0.6f, spin, 0.0f);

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
    bifrost_gxw_mtx_rot_xyz_deg(w, angle_deg, angle_deg * 0.75f, 0.0f);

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
            build_scene_stress_grid(&w, angle_deg);
            break;
        case BIFROST_SCENE_ASPECT_FRAMING:
            build_scene_aspect_framing(&w, angle_deg);
            break;
        case BIFROST_SCENE_CUBE_PYRAMID:
        default:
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
