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

size_t bifrost_build_demo_gxfifo_frame(
    uint32_t *out_words,
    size_t max_words,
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
    bifrost_gxw_mtx_trans(&w, 0.0f, 0.0f, -3.6f);
    bifrost_gxw_polygon_attr(&w, (31u << 16) | (3u << 6)); /* Alpha 31, render front+back */

    /* 3. Object A: Central Rotating Cube (MTX_PUSH / POP + GX_PRIM_QUADS) */
    bifrost_gxw_mtx_push(&w);
    bifrost_gxw_mtx_rot_xyz_deg(&w, angle_deg, angle_deg * 0.75f, 0.0f);

    bifrost_gxw_begin(&w, GX_PRIM_QUADS);
    for (int i = 0; i < 24; i++) {
        bifrost_gxw_color_rgb8(&w, s_cube_quads[i].r, s_cube_quads[i].g, s_cube_quads[i].b);
        bifrost_gxw_vtx16(&w, s_cube_quads[i].x, s_cube_quads[i].y, s_cube_quads[i].z);
    }
    bifrost_gxw_end(&w);
    bifrost_gxw_mtx_pop(&w, 1);

    /* 4. Object B: Orbiting Satellite Pyramid (exercises hierarchical stack + widescreen FOV!) */
    bifrost_gxw_mtx_push(&w);
    bifrost_gxw_mtx_rot_xyz_deg(&w, 0.0f, -angle_deg * 1.4f, 15.0f);
    bifrost_gxw_mtx_trans(&w, 1.95f, 0.0f, 0.0f);
    bifrost_gxw_mtx_scale(&w, 0.35f, 0.35f, 0.35f);
    bifrost_gxw_mtx_rot_xyz_deg(&w, angle_deg * 2.0f, angle_deg * 1.5f, 0.0f);

    bifrost_gxw_begin(&w, GX_PRIM_TRIANGLES);
    for (int i = 0; i < 12; i++) {
        bifrost_gxw_color_rgb8(&w, s_pyramid_tris[i].r, s_pyramid_tris[i].g, s_pyramid_tris[i].b);
        bifrost_gxw_vtx16(&w, s_pyramid_tris[i].x, s_pyramid_tris[i].y, s_pyramid_tris[i].z);
    }
    bifrost_gxw_end(&w);
    bifrost_gxw_mtx_pop(&w, 1);

    /* 5. Commit frame */
    bifrost_gxw_swap_buffers(&w, 0u);
    return w.len;
}
