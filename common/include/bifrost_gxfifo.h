#ifndef BIFROST_GXFIFO_H
#define BIFROST_GXFIFO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "bifrost_dl_cache.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Nintendo DS Hardware GXFIFO (0x04000400) Command Opcodes & State Machine
 * ========================================================================= */

#define GX_CMD_NOP             0x00u
#define GX_CMD_MTX_MODE        0x10u
#define GX_CMD_MTX_PUSH        0x11u
#define GX_CMD_MTX_POP         0x12u
#define GX_CMD_MTX_STORE       0x13u
#define GX_CMD_MTX_RESTORE     0x14u
#define GX_CMD_MTX_IDENTITY    0x15u
#define GX_CMD_MTX_LOAD_4x4    0x16u
#define GX_CMD_MTX_LOAD_4x3    0x17u
#define GX_CMD_MTX_MULT_4x4    0x18u
#define GX_CMD_MTX_MULT_4x3    0x19u
#define GX_CMD_MTX_MULT_3x3    0x1Au
#define GX_CMD_MTX_SCALE       0x1Bu
#define GX_CMD_MTX_TRANS       0x1Cu

#define GX_CMD_COLOR           0x20u
#define GX_CMD_NORMAL          0x21u
#define GX_CMD_TEXCOORD        0x22u
#define GX_CMD_VTX_16          0x23u
#define GX_CMD_VTX_10          0x24u
#define GX_CMD_VTX_XY          0x25u
#define GX_CMD_VTX_XZ          0x26u
#define GX_CMD_VTX_YZ          0x27u
#define GX_CMD_VTX_DIFF        0x28u
#define GX_CMD_POLYGON_ATTR    0x29u
#define GX_CMD_TEXIMAGE_PARAM  0x2Au
#define GX_CMD_PLTT_BASE       0x2Bu

#define GX_CMD_DIF_AMB         0x30u
#define GX_CMD_SPE_EMI         0x31u
#define GX_CMD_LIGHT_VECTOR    0x32u
#define GX_CMD_LIGHT_COLOR     0x33u
#define GX_CMD_SHININESS       0x34u

#define GX_CMD_BEGIN_VTXS      0x40u
#define GX_CMD_END_VTXS        0x41u
#define GX_CMD_SWAP_BUFFERS    0x50u
#define GX_CMD_VIEWPORT        0x60u
#define GX_CMD_BOX_TEST        0x70u
#define GX_CMD_POS_TEST        0x71u
#define GX_CMD_VEC_TEST        0x72u
#define GX_CMD_BIFROST_CALL_DL 0xFEu /* Virtual 1-param opcode: execute cached DL slot */

/* Matrix modes (MTX_MODE parameter & 3) */
#define GX_MTX_MODE_PROJECTION 0u
#define GX_MTX_MODE_POSITION   1u
#define GX_MTX_MODE_POS_VECTOR 2u
#define GX_MTX_MODE_TEXTURE    3u

/* Primitive types (BEGIN_VTXS parameter & 3) */
#define GX_PRIM_TRIANGLES      0u
#define GX_PRIM_QUADS          1u
#define GX_PRIM_TRI_STRIP      2u
#define GX_PRIM_QUAD_STRIP     3u

/* POLYGON_ATTR bitfields (DS 0x040004A4) */
#define GX_POLYATTR_LIGHT_MASK         0x0Fu
#define GX_POLYATTR_MODE_SHIFT         4u
#define GX_POLYATTR_MODE_MODULATE      0u
#define GX_POLYATTR_MODE_DECAL         1u
#define GX_POLYATTR_MODE_TOON          2u
#define GX_POLYATTR_MODE_SHADOW        3u
#define GX_POLYATTR_BACK               (1u << 6u)
#define GX_POLYATTR_FRONT              (1u << 7u)
#define GX_POLYATTR_TRANS_DEPTH_WRITE  (1u << 11u)
#define GX_POLYATTR_DEPTH_EQUAL        (1u << 14u)
#define GX_POLYATTR_FOG                (1u << 15u)
#define GX_POLYATTR_ALPHA_SHIFT        16u
#define GX_POLYATTR_ID_SHIFT           24u
#define GX_POLYATTR_ID_MASK            0x3Fu

/* DS Fixed-point helpers (1.19.12 fx32 and 1.3.12 v16) */
#define BIFROST_FX32_ONE       4096
#define BIFROST_FLOAT_TO_FX32(f) ((int32_t)((f) * 4096.0f))
#define BIFROST_FX32_TO_FLOAT(x) ((float)(x) * (1.0f / 4096.0f))
#define BIFROST_FLOAT_TO_V16(f)  ((int16_t)((f) * 4096.0f))

/* 3DS Target Aspect-Ratio Projection Modes */
typedef enum {
    BIFROST_ASPECT_WIDESCREEN_400x240 = 0, /* True 15:9 widescreen: proj[0] *= 0.8f */
    BIFROST_ASPECT_PILLARBOX_320x240  = 1, /* Exact 4:3 centered: unmodified proj   */
    BIFROST_ASPECT_STRETCH_400x240    = 2  /* Stretched 4:3 across 400x240          */
} BifrostAspectMode;

typedef struct {
    float m[16]; /* DS row-vector layout: rows 0..2 = X,Y,Z basis; row 3 = translation */
} BifrostMtx4x4;

typedef struct {
    float m[9]; /* DS row-vector 3x3 Direction/Vector matrix */
} BifrostMtx3x3;

/* Output triangulated vertex in View Space (pre-multiplied by active DS ModelView) */
typedef struct {
    float   x, y, z;
    uint8_t r, g, b, a;
    float   u, v;
} BifrostTriVertex; /* 24 bytes exact */

/* Draw batch produced by bifrost_gx_execute_batched() for texture/attr state changes */
typedef struct {
    uint32_t      first_vert;
    uint32_t      vert_count;
    uint32_t      teximage_param;
    uint32_t      pltt_base;
    uint32_t      polygon_attr;
    BifrostMtx4x4 proj;
} BifrostDrawBatch;

#define BIFROST_MV_STACK_DEPTH 32u

typedef struct {
    /* ---- Hot per-vertex & per-normal working set (all within +512 B of base
     * for single-instruction ARM32 VFPv2 [r0, #imm] addressing & tight L1 footprint) ---- */
    BifrostMtx4x4 pos_curr;

    float cur_x, cur_y, cur_z; /* Untransformed local position (for VTX_XY/XZ/YZ/DIFF) */
    float out_u, out_v;        /* Pre-normalized/pre-transformed UV ready for vertex emit */
    union {
        uint8_t  c[4];         /* r, g, b, a */
        uint32_t u32;
    } cur_rgba;

    uint32_t prim_type;
    uint32_t prim_vtx_count;
    bool     in_begin;
    bool     uv_mode1_active;
    bool     uv_mode3_active;
    bool     has_specular;
    bool     use_shininess;
    uint8_t  tex_fmt;
    uint8_t  tex_coord_mode;
    uint8_t  light_vec_dirty;  /* Bitmask (0..3): light_md/light_mh need vec_curr rebuild */
    uint8_t  light_mat_dirty;  /* Bitmask (0..3): baked_dif/spe/amb need material rebuild */
    uint8_t  light_base_mask;  /* Cached light_mask for light_base[3] (0xFF = invalid) */
    uint8_t  pad_hot_[2];

    BifrostTriVertex staging[4];

    float inv_tex_w, inv_tex_h;
    float raw_u, raw_v;        /* Last unmodified TEXCOORD value (for UV modes 1/2/3) */
    float cur_u, cur_v;        /* Active pre-normalization UV (for UV mode 2 / param changes) */

    uint32_t teximage_param;
    uint32_t pltt_base;
    uint32_t polygon_attr;
    uint32_t pending_polygon_attr; /* Latched into polygon_attr on BEGIN_VTXS */

    /* Lazy model-space lighting & 255-scaled material products */
    float light_base[3];       /* mat_emi*255 + sum_{active}(lc*mat_amb*255) + 0.5f */
    float light_md[4][3];      /* -(vec_curr * light_dir[i]^T)  * (1/512) */
    float light_mh[4][3];      /* -(vec_curr * light_half[i]^T) * (1/512) */
    float baked_dif[4][3];     /* light_color[i] * mat_dif * 255 */
    float baked_spe[4][3];     /* light_color[i] * mat_spe * 255 */
    float baked_amb[4][3];     /* light_color[i] * mat_amb * 255 */

    /* ---- Cold state (matrix stacks, raw lighting inputs, shininess LUT) ---- */
    uint32_t mtx_mode;
    uint32_t pos_sp;
    uint32_t viewport;
    uint32_t swap_flags;
    bool     frame_swapped;

    BifrostMtx4x4 proj_curr;
    BifrostMtx4x4 proj_store;
    BifrostMtx4x4 tex_curr;
    BifrostMtx4x4 tex_store;
    BifrostMtx3x3 vec_curr;

    float   light_dir[4][3];
    float   light_half[4][3];
    float   light_color[4][3];
    float   mat_dif[3];
    float   mat_amb[3];
    float   mat_spe[3];
    float   mat_emi[3];
    uint8_t shininess[128];

    BifrostMtx4x4 pos_stack[BIFROST_MV_STACK_DEPTH];
    BifrostMtx3x3 vec_stack[BIFROST_MV_STACK_DEPTH];
} BifrostGxState;

/* =========================================================================
 * Decoder / State Machine API
 * ========================================================================= */

void   bifrost_gx_init(BifrostGxState *st);
void   bifrost_gx_reset_frame(BifrostGxState *st);
size_t bifrost_gx_cmd_param_words(uint8_t cmd);

/*
 * Executes a buffer of packed 32-bit DS GXFIFO words, transforming vertices by
 * the active DS ModelView matrix and emitting triangulated GPU_TRIANGLES
 * vertices into `out_tris` (up to `max_tris_verts`, multiple of 3).
 * Returns total number of triangle vertices emitted.
 */
size_t bifrost_gx_execute(
    BifrostGxState *st,
    const uint32_t *words,
    size_t word_count,
    BifrostTriVertex *out_tris,
    size_t max_tris_verts
);

/*
 * Same as bifrost_gx_execute(), additionally splitting emitted triangles into
 * BifrostDrawBatch spans whenever teximage_param, pltt_base, or polygon_attr
 * changes. When a texture format is active, vertex UVs are normalized by
 * texture width/height (and transformed by tex_curr in coord_mode == 1).
 */
size_t bifrost_gx_execute_batched(
    BifrostGxState *st,
    const uint32_t *words,
    size_t word_count,
    BifrostTriVertex *out_tris,
    size_t max_tris_verts,
    BifrostDrawBatch *out_batches,
    size_t max_batches,
    size_t *out_batch_count
);

typedef bool (*BifrostShouldYieldFn)(void *user);

#define BIFROST_GX_SLICE_MAX_DEPTH 3u

typedef struct {
    size_t   idx;
    uint32_t rem;
    uint32_t word_count;
    uint16_t dl_id;
    uint16_t pad;
} BifrostGxSliceFrame;

typedef struct {
    BifrostGxSliceFrame stack[BIFROST_GX_SLICE_MAX_DEPTH];
    size_t   out_count;
    size_t   batch_count;
    uint32_t proj_gen;
    uint32_t last_batch_proj_gen;
    uint8_t  depth;
    uint8_t  started;
    uint8_t  done;
    uint8_t  pad;
} BifrostGxSliceCursor;

size_t bifrost_gx_execute_batched_cached(
    BifrostGxState *st,
    const uint32_t *words,
    size_t word_count,
    BifrostDlCache *dl_cache,
    BifrostTriVertex *out_tris,
    size_t max_tris_verts,
    BifrostDrawBatch *out_batches,
    size_t max_batches,
    size_t *out_batch_count
);

/*
 * Resumable version of bifrost_gx_execute_batched_cached().
 * Yields cleanly only at top-level (depth == 0, never mid-CALL_DL) so
 * incoming DL_DEF compaction between slices cannot invalidate pointers.
 * Returns true when execution completes, false if yielded early.
 */
bool bifrost_gx_execute_batched_cached_sliced(
    BifrostGxState *st,
    const uint32_t *words,
    size_t word_count,
    BifrostDlCache *dl_cache,
    BifrostTriVertex *out_tris,
    size_t max_tris_verts,
    BifrostDrawBatch *out_batches,
    size_t max_batches,
    BifrostGxSliceCursor *cursor,
    BifrostShouldYieldFn should_yield,
    void *yield_user
);

/*
 * Exports the active Projection matrix adjusted for the 3DS screen in
 * column-vector row-major order (`out_rows[row][col]`, matching PICA200 `dp4`
 * vertex shader rows: outpos.x = dot(row0, v_view), etc.).
 */
void bifrost_gx_build_pica_projection(
    const BifrostMtx4x4 *proj,
    BifrostAspectMode aspect,
    float out_rows[4][4]
);

void bifrost_gx_get_pica_projection(
    const BifrostGxState *st,
    BifrostAspectMode aspect,
    float out_rows[4][4]
);

/* =========================================================================
 * Packed GXFIFO Command Stream Builder (Used by NDS Producer & Host Tests)
 * ========================================================================= */

typedef struct {
    uint32_t *buf;
    size_t    cap;
    size_t    len;
    /* Open 4-command pack state */
    size_t    pack_idx;
    unsigned  pack_slot; /* 0..4 */
} BifrostGxWriter;

void bifrost_gxw_init(BifrostGxWriter *w, uint32_t *buf, size_t cap_words);
void bifrost_gxw_cmd(BifrostGxWriter *w, uint8_t cmd, const uint32_t *params, size_t param_count);
void bifrost_gxw_flush_pack(BifrostGxWriter *w);

/* Convenience emitters producing genuine DS GXFIFO hardware command words */
void bifrost_gxw_mtx_mode(BifrostGxWriter *w, uint32_t mode);
void bifrost_gxw_mtx_push(BifrostGxWriter *w);
void bifrost_gxw_mtx_pop(BifrostGxWriter *w, int32_t count);
void bifrost_gxw_mtx_identity(BifrostGxWriter *w);
void bifrost_gxw_mtx_perspective(BifrostGxWriter *w, float fov_y_deg, float aspect, float z_near, float z_far);
void bifrost_gxw_mtx_trans(BifrostGxWriter *w, float x, float y, float z);
void bifrost_gxw_mtx_scale(BifrostGxWriter *w, float x, float y, float z);
void bifrost_gxw_mtx_rot_xyz_deg(BifrostGxWriter *w, float rx_deg, float ry_deg, float rz_deg);
void bifrost_gxw_polygon_attr(BifrostGxWriter *w, uint32_t attr);
void bifrost_gxw_teximage_param(BifrostGxWriter *w, uint32_t param);
void bifrost_gxw_pltt_base(BifrostGxWriter *w, uint32_t pltt_base);
void bifrost_gxw_texcoord(BifrostGxWriter *w, float s_texels, float t_texels);
void bifrost_gxw_normal(BifrostGxWriter *w, float nx, float ny, float nz);
void bifrost_gxw_dif_amb(BifrostGxWriter *w, uint16_t dif_bgr555, uint16_t amb_bgr555, bool set_vtx_color);
void bifrost_gxw_spe_emi(BifrostGxWriter *w, uint16_t spe_bgr555, uint16_t emi_bgr555, bool use_shininess);
void bifrost_gxw_light_vector(BifrostGxWriter *w, uint32_t light_idx, float lx, float ly, float lz);
void bifrost_gxw_light_color(BifrostGxWriter *w, uint32_t light_idx, uint16_t bgr555);
void bifrost_gxw_shininess(BifrostGxWriter *w, const uint8_t table[128]);
void bifrost_gxw_begin(BifrostGxWriter *w, uint32_t prim_type);
void bifrost_gxw_end(BifrostGxWriter *w);
void bifrost_gxw_color_rgb8(BifrostGxWriter *w, uint8_t r, uint8_t g, uint8_t b);
void bifrost_gxw_vtx16(BifrostGxWriter *w, float x, float y, float z);
void bifrost_gxw_vtx_diff(BifrostGxWriter *w, float dx, float dy, float dz);
void bifrost_gxw_swap_buffers(BifrostGxWriter *w, uint32_t flags);

#ifdef __cplusplus
}
#endif

#endif /* BIFROST_GXFIFO_H */
