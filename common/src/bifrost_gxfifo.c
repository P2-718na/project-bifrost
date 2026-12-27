#include "bifrost_gxfifo.h"
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#if defined(__GNUC__) || defined(__clang__)
#define BIFROST_NOINLINE    __attribute__((noinline))
#define BIFROST_LIKELY(x)   __builtin_expect(!!(x), 1)
#define BIFROST_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define BIFROST_NOINLINE
#define BIFROST_LIKELY(x)   (x)
#define BIFROST_UNLIKELY(x) (x)
#endif

static void mtx_set_identity(BifrostMtx4x4 *mtx) {
    float *m = mtx->m;
    m[0]  = 1.0f; m[1]  = 0.0f; m[2]  = 0.0f; m[3]  = 0.0f;
    m[4]  = 0.0f; m[5]  = 1.0f; m[6]  = 0.0f; m[7]  = 0.0f;
    m[8]  = 0.0f; m[9]  = 0.0f; m[10] = 1.0f; m[11] = 0.0f;
    m[12] = 0.0f; m[13] = 0.0f; m[14] = 0.0f; m[15] = 1.0f;
}

static void mtx3_set_identity(BifrostMtx3x3 *mtx) {
    float *m = mtx->m;
    m[0] = 1.0f; m[1] = 0.0f; m[2] = 0.0f;
    m[3] = 0.0f; m[4] = 1.0f; m[5] = 0.0f;
    m[6] = 0.0f; m[7] = 0.0f; m[8] = 1.0f;
}

static void mtx3_from_4x4(BifrostMtx3x3 *dst, const BifrostMtx4x4 *src) {
    dst->m[0] = src->m[0]; dst->m[1] = src->m[1]; dst->m[2] = src->m[2];
    dst->m[3] = src->m[4]; dst->m[4] = src->m[5]; dst->m[5] = src->m[6];
    dst->m[6] = src->m[8]; dst->m[7] = src->m[9]; dst->m[8] = src->m[10];
}

static void mtx3_pre_multiply_raw(BifrostMtx3x3 *curr, const float local[9]) {
    const float *cm = curr->m;
    float c0 = cm[0], c1 = cm[1], c2 = cm[2];
    float c3 = cm[3], c4 = cm[4], c5 = cm[5];
    float c6 = cm[6], c7 = cm[7], c8 = cm[8];
    float *dm = curr->m;
    for (int r = 0; r < 3; r++) {
        float l0 = local[r * 3 + 0];
        float l1 = local[r * 3 + 1];
        float l2 = local[r * 3 + 2];
        dm[r * 3 + 0] = l0 * c0 + l1 * c3 + l2 * c6;
        dm[r * 3 + 1] = l0 * c1 + l1 * c4 + l2 * c7;
        dm[r * 3 + 2] = l0 * c2 + l1 * c5 + l2 * c8;
    }
}

_Static_assert(sizeof(BifrostTriVertex) == 24u, "BifrostTriVertex must be 24 bytes");

static inline uint8_t c5_to_u8(uint32_t c5) {
    c5 &= 0x1Fu;
    return (uint8_t)((c5 << 3u) | (c5 >> 2u));
}

static inline void set_cur_rgb8(BifrostGxState *st, uint8_t r, uint8_t g, uint8_t b) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    st->cur_rgba.u32 = (st->cur_rgba.u32 & 0xFF000000u) |
                       ((uint32_t)r) |
                       ((uint32_t)g << 8u) |
                       ((uint32_t)b << 16u);
#else
    st->cur_rgba.c[0] = r;
    st->cur_rgba.c[1] = g;
    st->cur_rgba.c[2] = b;
#endif
}

static inline void unpack_bgr555(uint32_t c, float out[3]) {
    out[0] = (float)(c & 0x1Fu) * (1.0f / 31.0f);
    out[1] = (float)((c >> 5u) & 0x1Fu) * (1.0f / 31.0f);
    out[2] = (float)((c >> 10u) & 0x1Fu) * (1.0f / 31.0f);
}

static inline void latch_polygon_attr(BifrostGxState *st, uint32_t attr) {
    st->polygon_attr = attr;
    uint32_t alpha5 = (attr >> GX_POLYATTR_ALPHA_SHIFT) & 0x1Fu;
    /* Alpha 0 is wireframe mode with opaque lines on DS hardware */
    st->cur_rgba.c[3] = (alpha5 == 0u) ? 255u : c5_to_u8(alpha5);
}

/*
 * DS hardware matrix multiplication:
 * In DS row-vector convention (v' = v * Current), pushing a local transform L
 * pre-multiplies L onto Current: Current_new = L * Current_old
 * (identical in memory to column-major OpenGL glMultMatrixf: C_col * L_col).
 */
static void mtx_pre_multiply(BifrostMtx4x4 *curr, const BifrostMtx4x4 *local) {
    BifrostMtx4x4 res;
    const float *cm = curr->m;
    const float *lm = local->m;
    for (int r = 0; r < 4; r++) {
        float l0 = lm[r * 4 + 0];
        float l1 = lm[r * 4 + 1];
        float l2 = lm[r * 4 + 2];
        float l3 = lm[r * 4 + 3];
        res.m[r * 4 + 0] = l0 * cm[0] + l1 * cm[4] + l2 * cm[8]  + l3 * cm[12];
        res.m[r * 4 + 1] = l0 * cm[1] + l1 * cm[5] + l2 * cm[9]  + l3 * cm[13];
        res.m[r * 4 + 2] = l0 * cm[2] + l1 * cm[6] + l2 * cm[10] + l3 * cm[14];
        res.m[r * 4 + 3] = l0 * cm[3] + l1 * cm[7] + l2 * cm[11] + l3 * cm[15];
    }
    *curr = res;
}

static void mtx_pre_mult_4x3(BifrostMtx4x4 *curr, const float l[12]) {
    float cm[12];
    memcpy(cm, curr->m, sizeof(cm));
    float *dm = curr->m;
    for (int r = 0; r < 3; r++) {
        float l0 = l[r * 3 + 0];
        float l1 = l[r * 3 + 1];
        float l2 = l[r * 3 + 2];
        dm[r * 4 + 0] = l0 * cm[0] + l1 * cm[4] + l2 * cm[8];
        dm[r * 4 + 1] = l0 * cm[1] + l1 * cm[5] + l2 * cm[9];
        dm[r * 4 + 2] = l0 * cm[2] + l1 * cm[6] + l2 * cm[10];
        dm[r * 4 + 3] = l0 * cm[3] + l1 * cm[7] + l2 * cm[11];
    }
    float t0 = l[9], t1 = l[10], t2 = l[11];
    dm[12] += t0 * cm[0] + t1 * cm[4] + t2 * cm[8];
    dm[13] += t0 * cm[1] + t1 * cm[5] + t2 * cm[9];
    dm[14] += t0 * cm[2] + t1 * cm[6] + t2 * cm[10];
    dm[15] += t0 * cm[3] + t1 * cm[7] + t2 * cm[11];
}

static void mtx_pre_mult_3x3(BifrostMtx4x4 *curr, const float l[9]) {
    float cm[12];
    memcpy(cm, curr->m, sizeof(cm));
    float *dm = curr->m;
    for (int r = 0; r < 3; r++) {
        float l0 = l[r * 3 + 0];
        float l1 = l[r * 3 + 1];
        float l2 = l[r * 3 + 2];
        dm[r * 4 + 0] = l0 * cm[0] + l1 * cm[4] + l2 * cm[8];
        dm[r * 4 + 1] = l0 * cm[1] + l1 * cm[5] + l2 * cm[9];
        dm[r * 4 + 2] = l0 * cm[2] + l1 * cm[6] + l2 * cm[10];
        dm[r * 4 + 3] = l0 * cm[3] + l1 * cm[7] + l2 * cm[11];
    }
}

static inline void mtx_pre_scale(BifrostMtx4x4 *curr, float sx, float sy, float sz) {
    float *m = curr->m;
    m[0] *= sx; m[1] *= sx; m[2]  *= sx; m[3]  *= sx;
    m[4] *= sy; m[5] *= sy; m[6]  *= sy; m[7]  *= sy;
    m[8] *= sz; m[9] *= sz; m[10] *= sz; m[11] *= sz;
}

static inline void mtx_pre_trans(BifrostMtx4x4 *curr, float tx, float ty, float tz) {
    float *m = curr->m;
    m[12] += tx * m[0] + ty * m[4] + tz * m[8];
    m[13] += tx * m[1] + ty * m[5] + tz * m[9];
    m[14] += tx * m[2] + ty * m[6] + tz * m[10];
    m[15] += tx * m[3] + ty * m[7] + tz * m[11];
}

static inline void refresh_uv_out(BifrostGxState *st) {
    if (st->uv_mode1_active) {
        const float *tm = st->tex_curr.m;
        float ru = st->raw_u;
        float rv = st->raw_v;
        st->out_u = (ru * tm[0] + rv * tm[4] + tm[8]  + tm[12]) * st->inv_tex_w;
        st->out_v = (ru * tm[1] + rv * tm[5] + tm[9]  + tm[13]) * st->inv_tex_h;
    } else {
        st->out_u = st->cur_u * st->inv_tex_w;
        st->out_v = st->cur_v * st->inv_tex_h;
    }
}

static BifrostMtx4x4 *active_mtx(BifrostGxState *st) {
    switch (st->mtx_mode & 3u) {
        case GX_MTX_MODE_PROJECTION: return &st->proj_curr;
        case GX_MTX_MODE_TEXTURE:    return &st->tex_curr;
        default:                     return &st->pos_curr;
    }
}

void bifrost_gx_init(BifrostGxState *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    mtx_set_identity(&st->proj_curr);
    mtx_set_identity(&st->proj_store);
    mtx_set_identity(&st->pos_curr);
    mtx3_set_identity(&st->vec_curr);
    for (uint32_t i = 0; i < BIFROST_MV_STACK_DEPTH; i++) {
        mtx_set_identity(&st->pos_stack[i]);
        mtx3_set_identity(&st->vec_stack[i]);
    }
    mtx_set_identity(&st->tex_curr);
    mtx_set_identity(&st->tex_store);
    st->cur_rgba.c[0] = 255u;
    st->cur_rgba.c[1] = 255u;
    st->cur_rgba.c[2] = 255u;
    st->cur_rgba.c[3] = 255u;
    st->inv_tex_w = 1.0f;
    st->inv_tex_h = 1.0f;
    st->light_vec_dirty = 0x0Fu;
    st->light_mat_dirty = 0x0Fu;
    st->light_base_mask = 0xFFu;
    uint32_t def_attr = (31u << GX_POLYATTR_ALPHA_SHIFT) | GX_POLYATTR_FRONT | GX_POLYATTR_BACK;
    st->polygon_attr = def_attr;
    st->pending_polygon_attr = def_attr;
}

void bifrost_gx_reset_frame(BifrostGxState *st) {
    if (!st) return;
    st->frame_swapped = false;
    st->in_begin = false;
    st->prim_vtx_count = 0;
}

static const uint8_t k_gx_cmd_param_lut[256] = {
    [GX_CMD_NOP]             = 0u,
    [GX_CMD_MTX_MODE]        = 1u,
    [GX_CMD_MTX_PUSH]        = 0u,
    [GX_CMD_MTX_POP]         = 1u,
    [GX_CMD_MTX_STORE]       = 1u,
    [GX_CMD_MTX_RESTORE]     = 1u,
    [GX_CMD_MTX_IDENTITY]    = 0u,
    [GX_CMD_MTX_LOAD_4x4]    = 16u,
    [GX_CMD_MTX_LOAD_4x3]    = 12u,
    [GX_CMD_MTX_MULT_4x4]    = 16u,
    [GX_CMD_MTX_MULT_4x3]    = 12u,
    [GX_CMD_MTX_MULT_3x3]    = 9u,
    [GX_CMD_MTX_SCALE]       = 3u,
    [GX_CMD_MTX_TRANS]       = 3u,
    [GX_CMD_COLOR]           = 1u,
    [GX_CMD_NORMAL]          = 1u,
    [GX_CMD_TEXCOORD]        = 1u,
    [GX_CMD_VTX_16]          = 2u,
    [GX_CMD_VTX_10]          = 1u,
    [GX_CMD_VTX_XY]          = 1u,
    [GX_CMD_VTX_XZ]          = 1u,
    [GX_CMD_VTX_YZ]          = 1u,
    [GX_CMD_VTX_DIFF]        = 1u,
    [GX_CMD_POLYGON_ATTR]    = 1u,
    [GX_CMD_TEXIMAGE_PARAM]  = 1u,
    [GX_CMD_PLTT_BASE]       = 1u,
    [GX_CMD_DIF_AMB]         = 1u,
    [GX_CMD_SPE_EMI]         = 1u,
    [GX_CMD_LIGHT_VECTOR]    = 1u,
    [GX_CMD_LIGHT_COLOR]     = 1u,
    [GX_CMD_SHININESS]       = 32u,
    [GX_CMD_BEGIN_VTXS]      = 1u,
    [GX_CMD_END_VTXS]        = 0u,
    [GX_CMD_SWAP_BUFFERS]    = 1u,
    [GX_CMD_VIEWPORT]        = 1u,
    [GX_CMD_BOX_TEST]        = 3u,
    [GX_CMD_POS_TEST]        = 2u,
    [GX_CMD_VEC_TEST]        = 1u,
    [GX_CMD_BIFROST_CALL_DL] = 1u
};

static const float k_inv_tex_dim[8] = {
    1.0f / 8.0f,   1.0f / 16.0f,  1.0f / 32.0f,  1.0f / 64.0f,
    1.0f / 128.0f, 1.0f / 256.0f, 1.0f / 512.0f, 1.0f / 1024.0f
};

size_t bifrost_gx_cmd_param_words(uint8_t cmd) {
    return (size_t)k_gx_cmd_param_lut[cmd];
}

/* Single register-passed output/batch context (eliminates ARM32 stack spills) */
typedef struct {
    BifrostTriVertex *out_tris;
    size_t            max_verts;
    size_t            out_count;
    BifrostDrawBatch *batches;
    BifrostDrawBatch *active_batch; /* Latched while state matches; NULL on state change */
    size_t            max_batches;
    size_t            batch_count;
    uint32_t          proj_gen;
    uint32_t          last_batch_proj_gen;
} BifrostEmitCtx;

static BIFROST_NOINLINE void emit_tri_slow_batch(
    const BifrostGxState *st,
    BifrostEmitCtx *ctx,
    size_t start
) {
    if (!ctx->batches || ctx->max_batches == 0u) {
        return;
    }
    if (ctx->batch_count > 0u) {
        BifrostDrawBatch *prev = &ctx->batches[ctx->batch_count - 1u];
        if (prev->teximage_param == st->teximage_param &&
            prev->pltt_base      == st->pltt_base &&
            prev->polygon_attr   == st->polygon_attr &&
            ctx->last_batch_proj_gen == ctx->proj_gen &&
            (prev->first_vert + prev->vert_count) == (uint32_t)start) {
            prev->vert_count += 3u;
            ctx->active_batch = prev;
            return;
        }
    }
    if (ctx->batch_count < ctx->max_batches) {
        BifrostDrawBatch *nb = &ctx->batches[ctx->batch_count++];
        nb->first_vert     = (uint32_t)start;
        nb->vert_count     = 3u;
        nb->teximage_param = st->teximage_param;
        nb->pltt_base      = st->pltt_base;
        nb->polygon_attr   = st->polygon_attr;
        nb->proj           = st->proj_curr;
        ctx->last_batch_proj_gen = ctx->proj_gen;
        ctx->active_batch  = nb;
    }
}

static inline void emit_tri_fast(
    const BifrostGxState *st,
    BifrostEmitCtx *ctx,
    const BifrostTriVertex *a,
    const BifrostTriVertex *b,
    const BifrostTriVertex *c
) {
    size_t start = ctx->out_count;
    if (BIFROST_UNLIKELY(start + 3u > ctx->max_verts)) {
        return;
    }

    BifrostTriVertex *dst = ctx->out_tris + start;
    dst[0] = *a;
    dst[1] = *b;
    dst[2] = *c;
    ctx->out_count = start + 3u;

    if (BIFROST_LIKELY(ctx->active_batch != NULL)) {
        ctx->active_batch->vert_count += 3u;
    } else if (ctx->batches != NULL) {
        emit_tri_slow_batch(st, ctx, start);
    }
}

static void submit_current_vertex(BifrostGxState *st, BifrostEmitCtx *ctx) {
    if (BIFROST_UNLIKELY(!st->in_begin)) {
        return;
    }

    const float *m = st->pos_curr.m;
    const float lx = st->cur_x;
    const float ly = st->cur_y;
    const float lz = st->cur_z;

    float u_out = st->out_u;
    float v_out = st->out_v;
    if (BIFROST_UNLIKELY(st->uv_mode3_active)) {
        const float *tm = st->tex_curr.m;
        u_out = (st->raw_u + (lx * tm[0] + ly * tm[4] + lz * tm[8]) * (1.0f / 16.0f)) * st->inv_tex_w;
        v_out = (st->raw_v + (lx * tm[1] + ly * tm[5] + lz * tm[9]) * (1.0f / 16.0f)) * st->inv_tex_h;
    }

    BifrostTriVertex tv;
    tv.x = lx * m[0] + ly * m[4] + lz * m[8]  + m[12];
    tv.y = lx * m[1] + ly * m[5] + lz * m[9]  + m[13];
    tv.z = lx * m[2] + ly * m[6] + lz * m[10] + m[14];
    memcpy(&tv.r, st->cur_rgba.c, 4u);
    tv.u = u_out;
    tv.v = v_out;

    uint32_t n = st->prim_vtx_count;

    switch (st->prim_type & 3u) {
        case GX_PRIM_TRIANGLES: {
            if (n < 2u) {
                st->staging[n] = tv;
                st->prim_vtx_count = n + 1u;
            } else {
                emit_tri_fast(st, ctx, &st->staging[0], &st->staging[1], &tv);
                st->prim_vtx_count = 0u;
            }
            return;
        }
        case GX_PRIM_QUADS: {
            uint32_t slot = n & 3u;
            if (slot < 3u) {
                st->staging[slot] = tv;
            } else {
                emit_tri_fast(st, ctx, &st->staging[0], &st->staging[1], &st->staging[2]);
                emit_tri_fast(st, ctx, &st->staging[0], &st->staging[2], &tv);
            }
            st->prim_vtx_count = n + 1u;
            return;
        }
        case GX_PRIM_TRI_STRIP: {
            if (n < 2u) {
                st->staging[n] = tv;
            } else {
                if ((n & 1u) == 0u) {
                    emit_tri_fast(st, ctx, &st->staging[0], &st->staging[1], &tv);
                } else {
                    emit_tri_fast(st, ctx, &st->staging[1], &st->staging[0], &tv);
                }
                st->staging[0] = st->staging[1];
                st->staging[1] = tv;
            }
            st->prim_vtx_count = n + 1u;
            return;
        }
        case GX_PRIM_QUAD_STRIP: {
            if (n < 3u) {
                st->staging[n] = tv;
            } else if ((n & 1u) == 1u) {
                /* Pair (v0=staging[0], v1=staging[1]) with (v2=staging[2], v3=tv) */
                emit_tri_fast(st, ctx, &st->staging[0], &st->staging[1], &tv);
                emit_tri_fast(st, ctx, &st->staging[0], &tv, &st->staging[2]);
                st->staging[0] = st->staging[2];
                st->staging[1] = tv;
            } else {
                st->staging[2] = tv;
            }
            st->prim_vtx_count = n + 1u;
            return;
        }
    }
}

/* Branchless 10-bit signed extractors (compile to 2-cycle LSL + ASR on ARM32) */
static inline int32_t s10_bits0(uint32_t w)  { return (int32_t)(w << 22u) >> 22; }
static inline int32_t s10_bits10(uint32_t w) { return (int32_t)(w << 12u) >> 22; }
static inline int32_t s10_bits20(uint32_t w) { return (int32_t)(w <<  2u) >> 22; }

/* Lazily transforms active lights into model space (-(vec_curr * light^T) / 512)
 * and pre-bakes 255-scaled (light_color * material) products once per matrix/material change. */
static BIFROST_NOINLINE void update_light_cache(BifrostGxState *st, uint32_t light_mask) {
    uint32_t vdirty = (uint32_t)st->light_vec_dirty & light_mask;
    if (vdirty != 0u) {
        const float *vm = st->vec_curr.m;
        const float neg_inv512 = -(1.0f / 512.0f);
        uint32_t m = vdirty;
        for (uint32_t i = 0u; m != 0u; i++, m >>= 1u) {
            if ((m & 1u) == 0u) continue;
            const float *ld = st->light_dir[i];
            const float *lh = st->light_half[i];
            st->light_md[i][0] = (vm[0] * ld[0] + vm[1] * ld[1] + vm[2] * ld[2]) * neg_inv512;
            st->light_md[i][1] = (vm[3] * ld[0] + vm[4] * ld[1] + vm[5] * ld[2]) * neg_inv512;
            st->light_md[i][2] = (vm[6] * ld[0] + vm[7] * ld[1] + vm[8] * ld[2]) * neg_inv512;
            st->light_mh[i][0] = (vm[0] * lh[0] + vm[1] * lh[1] + vm[2] * lh[2]) * neg_inv512;
            st->light_mh[i][1] = (vm[3] * lh[0] + vm[4] * lh[1] + vm[5] * lh[2]) * neg_inv512;
            st->light_mh[i][2] = (vm[6] * lh[0] + vm[7] * lh[1] + vm[8] * lh[2]) * neg_inv512;
        }
        st->light_vec_dirty = (uint8_t)(st->light_vec_dirty & ~vdirty);
    }

    uint32_t mdirty = (uint32_t)st->light_mat_dirty & light_mask;
    if (mdirty != 0u) {
        uint32_t m = mdirty;
        for (uint32_t i = 0u; m != 0u; i++, m >>= 1u) {
            if ((m & 1u) == 0u) continue;
            float lr = st->light_color[i][0] * 255.0f;
            float lg = st->light_color[i][1] * 255.0f;
            float lb = st->light_color[i][2] * 255.0f;
            st->baked_dif[i][0] = lr * st->mat_dif[0];
            st->baked_dif[i][1] = lg * st->mat_dif[1];
            st->baked_dif[i][2] = lb * st->mat_dif[2];
            st->baked_spe[i][0] = lr * st->mat_spe[0];
            st->baked_spe[i][1] = lg * st->mat_spe[1];
            st->baked_spe[i][2] = lb * st->mat_spe[2];
            st->baked_amb[i][0] = lr * st->mat_amb[0];
            st->baked_amb[i][1] = lg * st->mat_amb[1];
            st->baked_amb[i][2] = lb * st->mat_amb[2];
        }
        st->light_mat_dirty = (uint8_t)(st->light_mat_dirty & ~mdirty);
        st->light_base_mask = 0xFFu;
    }

    if (st->light_base_mask != (uint8_t)light_mask) {
        float br = st->mat_emi[0] * 255.0f + 0.5f;
        float bg = st->mat_emi[1] * 255.0f + 0.5f;
        float bb = st->mat_emi[2] * 255.0f + 0.5f;
        uint32_t m = light_mask;
        for (uint32_t i = 0u; m != 0u; i++, m >>= 1u) {
            if ((m & 1u) == 0u) continue;
            br += st->baked_amb[i][0];
            bg += st->baked_amb[i][1];
            bb += st->baked_amb[i][2];
        }
        st->light_base[0] = br;
        st->light_base[1] = bg;
        st->light_base[2] = bb;
        st->light_base_mask = (uint8_t)light_mask;
    }
}

static void handle_normal_cmd(BifrostGxState *st, uint32_t raw) {
    float fnx = (float)s10_bits0(raw);
    float fny = (float)s10_bits10(raw);
    float fnz = (float)s10_bits20(raw);

    /* TexCoord transform mode 2 (Normal source) */
    if (BIFROST_UNLIKELY(st->tex_coord_mode == 2u)) {
        const float *tm = st->tex_curr.m;
        const float s = (1.0f / 512.0f) * (1.0f / 16.0f);
        st->cur_u = st->raw_u + (fnx * tm[0] + fny * tm[4] + fnz * tm[8]) * s;
        st->cur_v = st->raw_v + (fnx * tm[1] + fny * tm[5] + fnz * tm[9]) * s;
        st->out_u = st->cur_u * st->inv_tex_w;
        st->out_v = st->cur_v * st->inv_tex_h;
    }

    uint32_t attr = st->in_begin ? st->polygon_attr : st->pending_polygon_attr;
    uint32_t light_mask = attr & 0x0Fu;

    if (BIFROST_UNLIKELY((((uint32_t)(st->light_vec_dirty | st->light_mat_dirty) & light_mask) != 0u) ||
                         (st->light_base_mask != (uint8_t)light_mask))) {
        update_light_cache(st, light_mask);
    }

    float acc_r = st->light_base[0];
    float acc_g = st->light_base[1];
    float acc_b = st->light_base[2];

    if (light_mask != 0u) {
        if (BIFROST_LIKELY(!st->has_specular)) {
            /* Fast diffuse-only path (most MKDS track & kart geometry) */
            uint32_t m = light_mask;
            uint32_t i = 0u;
            do {
                if (m & 1u) {
                    const float *md = st->light_md[i];
                    float diff = fnx * md[0] + fny * md[1] + fnz * md[2];
                    if (diff > 0.0f) {
                        if (diff > 1.0f) diff = 1.0f;
                        const float *bd = st->baked_dif[i];
                        acc_r += bd[0] * diff;
                        acc_g += bd[1] * diff;
                        acc_b += bd[2] * diff;
                    }
                }
                m >>= 1u;
                i++;
            } while (m != 0u);
        } else {
            uint32_t m = light_mask;
            uint32_t i = 0u;
            do {
                if (m & 1u) {
                    const float *md = st->light_md[i];
                    float diff = fnx * md[0] + fny * md[1] + fnz * md[2];
                    if (diff > 0.0f) {
                        if (diff > 1.0f) diff = 1.0f;
                        const float *bd = st->baked_dif[i];
                        acc_r += bd[0] * diff;
                        acc_g += bd[1] * diff;
                        acc_b += bd[2] * diff;
                    }

                    const float *mh = st->light_mh[i];
                    float spec_dot = fnx * mh[0] + fny * mh[1] + fnz * mh[2];
                    if (spec_dot < 0.0f) spec_dot = 0.0f;
                    else if (spec_dot > 1.0f) spec_dot = 1.0f;
                    float spec = spec_dot * spec_dot;
                    if (st->use_shininess) {
                        int idx = (int)(spec * 128.0f);
                        if (idx > 127) idx = 127;
                        spec = (float)st->shininess[idx] * (1.0f / 255.0f);
                    }
                    if (spec > 0.0f) {
                        const float *bs = st->baked_spe[i];
                        acc_r += bs[0] * spec;
                        acc_g += bs[1] * spec;
                        acc_b += bs[2] * spec;
                    }
                }
                m >>= 1u;
                i++;
            } while (m != 0u);
        }
    }

    int32_t ir = (int32_t)acc_r;
    int32_t ig = (int32_t)acc_g;
    int32_t ib = (int32_t)acc_b;
    if (ir > 255) ir = 255;
    if (ig > 255) ig = 255;
    if (ib > 255) ib = 255;
    set_cur_rgb8(st, (uint8_t)ir, (uint8_t)ig, (uint8_t)ib);
}

/* Cold state/matrix/light command handler: kept out-of-line so hot vertex/attribute
 * opcodes don't pay stack-frame allocation or callee-saved VFP register spills. */
static BIFROST_NOINLINE void execute_slow_cmd(
    BifrostGxState *st,
    uint8_t cmd,
    const uint32_t *p,
    BifrostEmitCtx *ctx
) {
    switch (cmd) {
        case GX_CMD_NOP:
            break;

        case GX_CMD_MTX_MODE:
            st->mtx_mode = p[0] & 3u;
            break;

        case GX_CMD_MTX_PUSH:
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION) {
                st->proj_store = st->proj_curr;
            } else if ((st->mtx_mode & 3u) == GX_MTX_MODE_TEXTURE) {
                st->tex_store = st->tex_curr;
            } else {
                if (st->pos_sp < BIFROST_MV_STACK_DEPTH) {
                    st->pos_stack[st->pos_sp] = st->pos_curr;
                    st->vec_stack[st->pos_sp] = st->vec_curr;
                    st->pos_sp++;
                }
            }
            break;

        case GX_CMD_MTX_POP: {
            uint32_t mode = st->mtx_mode & 3u;
            if (mode == GX_MTX_MODE_PROJECTION) {
                st->proj_curr = st->proj_store;
                ctx->proj_gen++;
                ctx->active_batch = NULL;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                st->tex_curr = st->tex_store;
                if (st->uv_mode1_active) refresh_uv_out(st);
            } else {
                /* 6-bit signed pop offset on DS hardware */
                int32_t pop_n = (int32_t)(p[0] << 26u) >> 26;
                int32_t target = (int32_t)st->pos_sp - pop_n;
                if (target < 0) target = 0;
                if (target >= (int32_t)BIFROST_MV_STACK_DEPTH) target = (int32_t)BIFROST_MV_STACK_DEPTH - 1;
                st->pos_sp = (uint32_t)target;
                st->pos_curr = st->pos_stack[st->pos_sp];
                st->vec_curr = st->vec_stack[st->pos_sp];
                st->light_vec_dirty = 0x0Fu;
            }
            break;
        }

        case GX_CMD_MTX_STORE: {
            uint32_t mode = st->mtx_mode & 3u;
            if (mode == GX_MTX_MODE_PROJECTION) {
                st->proj_store = st->proj_curr;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                st->tex_store = st->tex_curr;
            } else {
                uint32_t idx = p[0] & 0x1Fu;
                st->pos_stack[idx] = st->pos_curr;
                st->vec_stack[idx] = st->vec_curr;
            }
            break;
        }

        case GX_CMD_MTX_RESTORE: {
            uint32_t mode = st->mtx_mode & 3u;
            if (mode == GX_MTX_MODE_PROJECTION) {
                st->proj_curr = st->proj_store;
                ctx->proj_gen++;
                ctx->active_batch = NULL;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                st->tex_curr = st->tex_store;
                if (st->uv_mode1_active) refresh_uv_out(st);
            } else {
                uint32_t idx = p[0] & 0x1Fu;
                st->pos_curr = st->pos_stack[idx];
                st->vec_curr = st->vec_stack[idx];
                st->light_vec_dirty = 0x0Fu;
            }
            break;
        }

        case GX_CMD_MTX_IDENTITY: {
            uint32_t mode = st->mtx_mode & 3u;
            mtx_set_identity(active_mtx(st));
            if (mode == GX_MTX_MODE_PROJECTION) {
                ctx->proj_gen++;
                ctx->active_batch = NULL;
            } else if (mode == GX_MTX_MODE_POS_VECTOR) {
                mtx3_set_identity(&st->vec_curr);
                st->light_vec_dirty = 0x0Fu;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                if (st->uv_mode1_active) refresh_uv_out(st);
            }
            break;
        }

        case GX_CMD_MTX_LOAD_4x4: {
            uint32_t mode = st->mtx_mode & 3u;
            BifrostMtx4x4 *dst = active_mtx(st);
            for (int i = 0; i < 16; i++) {
                dst->m[i] = BIFROST_FX32_TO_FLOAT((int32_t)p[i]);
            }
            if (mode == GX_MTX_MODE_PROJECTION) {
                ctx->proj_gen++;
                ctx->active_batch = NULL;
            } else if (mode == GX_MTX_MODE_POS_VECTOR) {
                mtx3_from_4x4(&st->vec_curr, dst);
                st->light_vec_dirty = 0x0Fu;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                if (st->uv_mode1_active) refresh_uv_out(st);
            }
            break;
        }

        case GX_CMD_MTX_LOAD_4x3: {
            uint32_t mode = st->mtx_mode & 3u;
            BifrostMtx4x4 *dst = active_mtx(st);
            float *m = dst->m;
            m[0]  = BIFROST_FX32_TO_FLOAT((int32_t)p[0]);
            m[1]  = BIFROST_FX32_TO_FLOAT((int32_t)p[1]);
            m[2]  = BIFROST_FX32_TO_FLOAT((int32_t)p[2]);
            m[3]  = 0.0f;
            m[4]  = BIFROST_FX32_TO_FLOAT((int32_t)p[3]);
            m[5]  = BIFROST_FX32_TO_FLOAT((int32_t)p[4]);
            m[6]  = BIFROST_FX32_TO_FLOAT((int32_t)p[5]);
            m[7]  = 0.0f;
            m[8]  = BIFROST_FX32_TO_FLOAT((int32_t)p[6]);
            m[9]  = BIFROST_FX32_TO_FLOAT((int32_t)p[7]);
            m[10] = BIFROST_FX32_TO_FLOAT((int32_t)p[8]);
            m[11] = 0.0f;
            m[12] = BIFROST_FX32_TO_FLOAT((int32_t)p[9]);
            m[13] = BIFROST_FX32_TO_FLOAT((int32_t)p[10]);
            m[14] = BIFROST_FX32_TO_FLOAT((int32_t)p[11]);
            m[15] = 1.0f;
            if (mode == GX_MTX_MODE_PROJECTION) {
                ctx->proj_gen++;
                ctx->active_batch = NULL;
            } else if (mode == GX_MTX_MODE_POS_VECTOR) {
                mtx3_from_4x4(&st->vec_curr, dst);
                st->light_vec_dirty = 0x0Fu;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                if (st->uv_mode1_active) refresh_uv_out(st);
            }
            break;
        }

        case GX_CMD_MTX_MULT_4x4: {
            uint32_t mode = st->mtx_mode & 3u;
            BifrostMtx4x4 loc;
            for (int i = 0; i < 16; i++) {
                loc.m[i] = BIFROST_FX32_TO_FLOAT((int32_t)p[i]);
            }
            mtx_pre_multiply(active_mtx(st), &loc);
            if (mode == GX_MTX_MODE_PROJECTION) {
                ctx->proj_gen++;
                ctx->active_batch = NULL;
            } else if (mode == GX_MTX_MODE_POS_VECTOR) {
                float loc3[9] = {
                    loc.m[0], loc.m[1], loc.m[2],
                    loc.m[4], loc.m[5], loc.m[6],
                    loc.m[8], loc.m[9], loc.m[10]
                };
                mtx3_pre_multiply_raw(&st->vec_curr, loc3);
                st->light_vec_dirty = 0x0Fu;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                if (st->uv_mode1_active) refresh_uv_out(st);
            }
            break;
        }

        case GX_CMD_MTX_MULT_4x3: {
            uint32_t mode = st->mtx_mode & 3u;
            float loc[12];
            for (int i = 0; i < 12; i++) {
                loc[i] = BIFROST_FX32_TO_FLOAT((int32_t)p[i]);
            }
            mtx_pre_mult_4x3(active_mtx(st), loc);
            if (mode == GX_MTX_MODE_PROJECTION) {
                ctx->proj_gen++;
                ctx->active_batch = NULL;
            } else if (mode == GX_MTX_MODE_POS_VECTOR) {
                mtx3_pre_multiply_raw(&st->vec_curr, loc);
                st->light_vec_dirty = 0x0Fu;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                if (st->uv_mode1_active) refresh_uv_out(st);
            }
            break;
        }

        case GX_CMD_MTX_MULT_3x3: {
            uint32_t mode = st->mtx_mode & 3u;
            float loc[9];
            for (int i = 0; i < 9; i++) {
                loc[i] = BIFROST_FX32_TO_FLOAT((int32_t)p[i]);
            }
            mtx_pre_mult_3x3(active_mtx(st), loc);
            if (mode == GX_MTX_MODE_PROJECTION) {
                ctx->proj_gen++;
                ctx->active_batch = NULL;
            } else if (mode == GX_MTX_MODE_POS_VECTOR) {
                mtx3_pre_multiply_raw(&st->vec_curr, loc);
                st->light_vec_dirty = 0x0Fu;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                if (st->uv_mode1_active) refresh_uv_out(st);
            }
            break;
        }

        case GX_CMD_MTX_SCALE: {
            uint32_t mode = st->mtx_mode & 3u;
            float sx = BIFROST_FX32_TO_FLOAT((int32_t)p[0]);
            float sy = BIFROST_FX32_TO_FLOAT((int32_t)p[1]);
            float sz = BIFROST_FX32_TO_FLOAT((int32_t)p[2]);
            mtx_pre_scale(active_mtx(st), sx, sy, sz);
            if (mode == GX_MTX_MODE_PROJECTION) {
                ctx->proj_gen++;
                ctx->active_batch = NULL;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                if (st->uv_mode1_active) refresh_uv_out(st);
            }
            break;
        }

        case GX_CMD_MTX_TRANS: {
            uint32_t mode = st->mtx_mode & 3u;
            float tx = BIFROST_FX32_TO_FLOAT((int32_t)p[0]);
            float ty = BIFROST_FX32_TO_FLOAT((int32_t)p[1]);
            float tz = BIFROST_FX32_TO_FLOAT((int32_t)p[2]);
            mtx_pre_trans(active_mtx(st), tx, ty, tz);
            if (mode == GX_MTX_MODE_PROJECTION) {
                ctx->proj_gen++;
                ctx->active_batch = NULL;
            } else if (mode == GX_MTX_MODE_TEXTURE) {
                if (st->uv_mode1_active) refresh_uv_out(st);
            }
            break;
        }

        case GX_CMD_POLYGON_ATTR:
            st->pending_polygon_attr = p[0];
            if (!st->in_begin) {
                if (st->polygon_attr != p[0]) {
                    ctx->active_batch = NULL;
                }
                latch_polygon_attr(st, p[0]);
            }
            break;

        case GX_CMD_TEXIMAGE_PARAM: {
            uint32_t v = p[0];
            if (st->teximage_param != v) {
                ctx->active_batch = NULL;
            }
            st->teximage_param  = v;
            st->tex_fmt         = (uint8_t)((v >> 26u) & 7u);
            st->tex_coord_mode  = (uint8_t)((v >> 30u) & 3u);
            st->inv_tex_w       = (st->tex_fmt != 0u) ? k_inv_tex_dim[(v >> 20u) & 7u] : 1.0f;
            st->inv_tex_h       = (st->tex_fmt != 0u) ? k_inv_tex_dim[(v >> 23u) & 7u] : 1.0f;
            st->uv_mode1_active = (st->tex_fmt != 0u && st->tex_coord_mode == 1u);
            st->uv_mode3_active = (st->tex_fmt != 0u && st->tex_coord_mode == 3u);
            refresh_uv_out(st);
            break;
        }

        case GX_CMD_PLTT_BASE:
            if (st->pltt_base != p[0]) {
                st->pltt_base = p[0];
                ctx->active_batch = NULL;
            }
            break;

        case GX_CMD_DIF_AMB:
            unpack_bgr555(p[0], st->mat_dif);
            unpack_bgr555(p[0] >> 16u, st->mat_amb);
            st->light_mat_dirty = 0x0Fu;
            st->light_base_mask = 0xFFu;
            if ((p[0] & (1u << 15u)) != 0u) {
                set_cur_rgb8(st, c5_to_u8(p[0]), c5_to_u8(p[0] >> 5u), c5_to_u8(p[0] >> 10u));
            }
            break;

        case GX_CMD_SPE_EMI:
            unpack_bgr555(p[0], st->mat_spe);
            unpack_bgr555(p[0] >> 16u, st->mat_emi);
            st->has_specular    = ((p[0] & 0x7FFFu) != 0u);
            st->use_shininess   = ((p[0] & (1u << 15u)) != 0u);
            st->light_mat_dirty = 0x0Fu;
            st->light_base_mask = 0xFFu;
            break;

        case GX_CMD_LIGHT_VECTOR: {
            uint32_t li = (p[0] >> 30u) & 3u;
            float lx = (float)s10_bits0(p[0])  * (1.0f / 512.0f);
            float ly = (float)s10_bits10(p[0]) * (1.0f / 512.0f);
            float lz = (float)s10_bits20(p[0]) * (1.0f / 512.0f);
            const float *vm = st->vec_curr.m;
            float dx = lx * vm[0] + ly * vm[3] + lz * vm[6];
            float dy = lx * vm[1] + ly * vm[4] + lz * vm[7];
            float dz = lx * vm[2] + ly * vm[5] + lz * vm[8];
            st->light_dir[li][0] = dx;
            st->light_dir[li][1] = dy;
            st->light_dir[li][2] = dz;
            st->light_half[li][0] = dx * 0.5f;
            st->light_half[li][1] = dy * 0.5f;
            st->light_half[li][2] = (dz - 1.0f) * 0.5f;
            st->light_vec_dirty |= (uint8_t)(1u << li);
            break;
        }

        case GX_CMD_LIGHT_COLOR: {
            uint32_t li = (p[0] >> 30u) & 3u;
            unpack_bgr555(p[0], st->light_color[li]);
            st->light_mat_dirty |= (uint8_t)(1u << li);
            st->light_base_mask = 0xFFu;
            break;
        }

        case GX_CMD_SHININESS:
            memcpy(st->shininess, p, 128u);
            break;

        case GX_CMD_BEGIN_VTXS:
            if (st->polygon_attr != st->pending_polygon_attr) {
                ctx->active_batch = NULL;
            }
            latch_polygon_attr(st, st->pending_polygon_attr);
            st->in_begin = true;
            st->prim_type = p[0] & 3u;
            st->prim_vtx_count = 0u;
            break;

        case GX_CMD_END_VTXS:
            st->in_begin = false;
            break;

        case GX_CMD_SWAP_BUFFERS:
            st->swap_flags = p[0];
            st->frame_swapped = true;
            break;

        case GX_CMD_VIEWPORT:
            st->viewport = p[0];
            break;

        case GX_CMD_BOX_TEST:
        case GX_CMD_POS_TEST:
        case GX_CMD_VEC_TEST:
            break;

        default:
            break;
    }
}

/* Hot command dispatcher: handles 0x20..0x28 (COLOR, NORMAL, TEXCOORD, VTX_*) inline
 * without pushing callee-saved VFP registers or a 116-byte stack frame. */
static inline void execute_cmd_fast(
    BifrostGxState *st,
    uint8_t cmd,
    const uint32_t *p,
    BifrostEmitCtx *ctx
) {
    if (BIFROST_LIKELY(cmd >= GX_CMD_COLOR && cmd <= GX_CMD_VTX_DIFF)) {
        uint32_t w0 = p[0];
        switch (cmd) {
            case GX_CMD_VTX_16: {
                int16_t vx = (int16_t)(w0 & 0xFFFFu);
                int16_t vy = (int16_t)((w0 >> 16u) & 0xFFFFu);
                int16_t vz = (int16_t)(p[1] & 0xFFFFu);
                st->cur_x = (float)vx * (1.0f / 4096.0f);
                st->cur_y = (float)vy * (1.0f / 4096.0f);
                st->cur_z = (float)vz * (1.0f / 4096.0f);
                submit_current_vertex(st, ctx);
                return;
            }
            case GX_CMD_VTX_10:
                st->cur_x = (float)s10_bits0(w0)  * (1.0f / 64.0f);
                st->cur_y = (float)s10_bits10(w0) * (1.0f / 64.0f);
                st->cur_z = (float)s10_bits20(w0) * (1.0f / 64.0f);
                submit_current_vertex(st, ctx);
                return;

            case GX_CMD_VTX_XY:
                st->cur_x = (float)(int16_t)(w0 & 0xFFFFu)         * (1.0f / 4096.0f);
                st->cur_y = (float)(int16_t)((w0 >> 16u) & 0xFFFFu) * (1.0f / 4096.0f);
                submit_current_vertex(st, ctx);
                return;

            case GX_CMD_VTX_XZ:
                st->cur_x = (float)(int16_t)(w0 & 0xFFFFu)         * (1.0f / 4096.0f);
                st->cur_z = (float)(int16_t)((w0 >> 16u) & 0xFFFFu) * (1.0f / 4096.0f);
                submit_current_vertex(st, ctx);
                return;

            case GX_CMD_VTX_YZ:
                st->cur_y = (float)(int16_t)(w0 & 0xFFFFu)         * (1.0f / 4096.0f);
                st->cur_z = (float)(int16_t)((w0 >> 16u) & 0xFFFFu) * (1.0f / 4096.0f);
                submit_current_vertex(st, ctx);
                return;

            case GX_CMD_VTX_DIFF:
                st->cur_x += (float)s10_bits0(w0)  * (1.0f / 4096.0f);
                st->cur_y += (float)s10_bits10(w0) * (1.0f / 4096.0f);
                st->cur_z += (float)s10_bits20(w0) * (1.0f / 4096.0f);
                submit_current_vertex(st, ctx);
                return;

            case GX_CMD_TEXCOORD: {
                float ru = (float)(int16_t)(w0 & 0xFFFFu)          * (1.0f / 16.0f);
                float rv = (float)(int16_t)((w0 >> 16u) & 0xFFFFu) * (1.0f / 16.0f);
                st->raw_u = ru;
                st->raw_v = rv;
                st->cur_u = ru;
                st->cur_v = rv;
                if (BIFROST_LIKELY(!st->uv_mode1_active)) {
                    st->out_u = ru * st->inv_tex_w;
                    st->out_v = rv * st->inv_tex_h;
                } else {
                    const float *tm = st->tex_curr.m;
                    st->out_u = (ru * tm[0] + rv * tm[4] + tm[8]  + tm[12]) * st->inv_tex_w;
                    st->out_v = (ru * tm[1] + rv * tm[5] + tm[9]  + tm[13]) * st->inv_tex_h;
                }
                return;
            }

            case GX_CMD_NORMAL:
                handle_normal_cmd(st, w0);
                return;

            case GX_CMD_COLOR:
                set_cur_rgb8(st, c5_to_u8(w0), c5_to_u8(w0 >> 5u), c5_to_u8(w0 >> 10u));
                return;
        }
    }
    execute_slow_cmd(st, cmd, p, ctx);
}

static void execute_stream_internal(
    BifrostGxState *st,
    const uint32_t *words,
    size_t word_count,
    BifrostDlCache *dl_cache,
    BifrostEmitCtx *ctx,
    int depth
) {
    size_t idx = 0;

    while (idx < word_count) {
        uint32_t rem = words[idx++];
        while (rem != 0u) {
            uint8_t cmd = (uint8_t)(rem & 0xFFu);
            rem >>= 8u;
            if (cmd == GX_CMD_NOP) {
                continue;
            }
            size_t nparams = (size_t)k_gx_cmd_param_lut[cmd];
            if (idx + nparams > word_count) {
                return; /* Truncated stream guard */
            }
            if (cmd == GX_CMD_BIFROST_CALL_DL) {
                if (dl_cache != NULL && depth < 2) {
                    uint32_t dl_id = words[idx] & 0xFFFFu;
                    if (dl_id < BIFROST_DL_MAX_SLOTS) {
                        BifrostDlSlot *ds = &dl_cache->slots[dl_id];
                        if (ds->ready && ds->total_bytes >= 4u &&
                            ds->offset + ds->total_bytes <= BIFROST_DL_POOL_BYTES) {
                            ds->last_used = ++dl_cache->access_tick;
                            const uint32_t *dl_words = (const uint32_t *)(dl_cache->pool + ds->offset);
                            execute_stream_internal(
                                st, dl_words, (size_t)(ds->total_bytes >> 2u),
                                dl_cache, ctx, depth + 1
                            );
                        }
                    }
                }
            } else {
                execute_cmd_fast(st, cmd, &words[idx], ctx);
            }
            idx += nparams;
        }
    }
}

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
) {
    if (out_batch_count) {
        *out_batch_count = 0u;
    }
    if (!st || (!words && word_count > 0u)) {
        return 0;
    }

    BifrostEmitCtx ctx;
    ctx.out_tris            = out_tris;
    ctx.max_verts           = max_tris_verts;
    ctx.out_count           = 0u;
    ctx.batches             = out_batches;
    ctx.active_batch        = NULL;
    ctx.max_batches         = max_batches;
    ctx.batch_count         = 0u;
    ctx.proj_gen            = 0u;
    ctx.last_batch_proj_gen = 0u;

    execute_stream_internal(st, words, word_count, dl_cache, &ctx, 0);

    if (out_batch_count) {
        *out_batch_count = ctx.batch_count;
    }
    return ctx.out_count;
}

/*
 * Resumable version of bifrost_gx_execute_batched_cached().
 * Uses an explicit pointer-free 3-level stack (depth 0..2) storing dl_id +
 * word index so it can yield safely every 32 commands even inside large
 * CALL_DL meshes, re-resolving dl_cache->slots[dl_id].offset on resume so
 * DL_DEF pool compaction between slices never invalidates pointers.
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
) {
    if (!cursor) {
        return true;
    }
    if (!st || (!words && word_count > 0u)) {
        cursor->started = 1u;
        cursor->done    = 1u;
        return true;
    }
    if (!cursor->started) {
        memset(cursor->stack, 0, sizeof(cursor->stack));
        cursor->stack[0].word_count = (uint32_t)word_count;
        cursor->stack[0].dl_id      = 0xFFFFu;
        cursor->out_count           = 0u;
        cursor->batch_count         = 0u;
        cursor->proj_gen            = 0u;
        cursor->last_batch_proj_gen = 0u;
        cursor->depth               = 0u;
        cursor->started             = 1u;
        cursor->done                = 0u;
        cursor->pad                 = 0u;
    }
    if (cursor->done) {
        return true;
    }
    if (cursor->depth >= BIFROST_GX_SLICE_MAX_DEPTH) {
        cursor->depth = 0u;
    }

    BifrostEmitCtx ctx;
    ctx.out_tris            = out_tris;
    ctx.max_verts           = max_tris_verts;
    ctx.out_count           = cursor->out_count;
    ctx.batches             = out_batches;
    ctx.active_batch        = NULL;
    ctx.max_batches         = max_batches;
    ctx.batch_count         = cursor->batch_count;
    ctx.proj_gen            = cursor->proj_gen;
    ctx.last_batch_proj_gen = cursor->last_batch_proj_gen;

    uint32_t cmds_since_check = 0u;

    for (;;) {
        uint8_t d = cursor->depth;
        BifrostGxSliceFrame *f = &cursor->stack[d];
        const uint32_t *cur_words = words;
        size_t cur_wc = word_count;

        if (d > 0u) {
            if (dl_cache == NULL || f->dl_id >= BIFROST_DL_MAX_SLOTS) {
                st->in_begin = false;
                cursor->depth = (uint8_t)(d - 1u);
                continue;
            }
            const BifrostDlSlot *ds = &dl_cache->slots[f->dl_id];
            if (!ds->ready || ds->total_bytes < 4u ||
                ds->offset + ds->total_bytes > BIFROST_DL_POOL_BYTES ||
                (ds->total_bytes >> 2u) != f->word_count) {
                st->in_begin = false;
                cursor->depth = (uint8_t)(d - 1u);
                continue;
            }
            cur_words = (const uint32_t *)(dl_cache->pool + ds->offset);
            cur_wc = (size_t)f->word_count;
        }

        size_t idx = f->idx;
        uint32_t rem = f->rem;
        bool pushed_dl = false;

        while (rem != 0u || idx < cur_wc) {
            if (rem == 0u) {
                rem = cur_words[idx++];
            }
            while (rem != 0u) {
                uint8_t cmd = (uint8_t)(rem & 0xFFu);
                rem >>= 8u;
                if (cmd == GX_CMD_NOP) {
                    continue;
                }
                size_t nparams = (size_t)k_gx_cmd_param_lut[cmd];
                if (BIFROST_UNLIKELY(idx + nparams > cur_wc)) {
                    idx = cur_wc;
                    rem = 0u;
                    break; /* Truncated stream guard */
                }
                if (BIFROST_UNLIKELY(cmd == GX_CMD_BIFROST_CALL_DL)) {
                    uint32_t dl_id = cur_words[idx] & 0xFFFFu;
                    idx += nparams;
                    cmds_since_check++;
                    if (dl_cache != NULL && (d + 1u) < BIFROST_GX_SLICE_MAX_DEPTH &&
                        dl_id < BIFROST_DL_MAX_SLOTS) {
                        BifrostDlSlot *ds = &dl_cache->slots[dl_id];
                        if (ds->ready && ds->total_bytes >= 4u &&
                            ds->offset + ds->total_bytes <= BIFROST_DL_POOL_BYTES) {
                            ds->last_used = ++dl_cache->access_tick;
                            f->idx = idx;
                            f->rem = rem;
                            uint8_t nd = (uint8_t)(d + 1u);
                            cursor->stack[nd].idx        = 0u;
                            cursor->stack[nd].rem        = 0u;
                            cursor->stack[nd].word_count = ds->total_bytes >> 2u;
                            cursor->stack[nd].dl_id      = (uint16_t)dl_id;
                            cursor->stack[nd].pad        = 0u;
                            cursor->depth                = nd;
                            pushed_dl = true;
                            break;
                        }
                    }
                } else {
                    execute_cmd_fast(st, cmd, &cur_words[idx], &ctx);
                    idx += nparams;
                    cmds_since_check++;
                }

                if (BIFROST_UNLIKELY(cmds_since_check >= 32u)) {
                    cmds_since_check = 0u;
                    if (should_yield != NULL &&
                        (rem != 0u || idx < cur_wc || d > 0u) &&
                        should_yield(yield_user)) {
                        f->idx                      = idx;
                        f->rem                      = rem;
                        cursor->out_count           = ctx.out_count;
                        cursor->batch_count         = ctx.batch_count;
                        cursor->proj_gen            = ctx.proj_gen;
                        cursor->last_batch_proj_gen = ctx.last_batch_proj_gen;
                        return false;
                    }
                }
            }
            if (pushed_dl) {
                break;
            }
        }

        if (pushed_dl) {
            continue;
        }

        f->idx = idx;
        f->rem = 0u;
        if (d == 0u) {
            break;
        }
        cursor->depth = (uint8_t)(d - 1u);
    }

    cursor->out_count           = ctx.out_count;
    cursor->batch_count         = ctx.batch_count;
    cursor->proj_gen            = ctx.proj_gen;
    cursor->last_batch_proj_gen = ctx.last_batch_proj_gen;
    cursor->done                = 1u;
    return true;
}

size_t bifrost_gx_execute_batched(
    BifrostGxState *st,
    const uint32_t *words,
    size_t word_count,
    BifrostTriVertex *out_tris,
    size_t max_tris_verts,
    BifrostDrawBatch *out_batches,
    size_t max_batches,
    size_t *out_batch_count
) {
    return bifrost_gx_execute_batched_cached(
        st, words, word_count, NULL,
        out_tris, max_tris_verts, out_batches, max_batches, out_batch_count
    );
}

size_t bifrost_gx_execute(
    BifrostGxState *st,
    const uint32_t *words,
    size_t word_count,
    BifrostTriVertex *out_tris,
    size_t max_tris_verts
) {
    return bifrost_gx_execute_batched(st, words, word_count, out_tris, max_tris_verts, NULL, 0u, NULL);
}

void bifrost_gx_build_pica_projection(
    const BifrostMtx4x4 *proj,
    BifrostAspectMode aspect,
    float out_rows[4][4]
) {
    const float *p = proj->m;
    float x_scale = 1.0f;
    bool is_ortho = (p[11] == 0.0f && p[15] != 0.0f);
    if (aspect == BIFROST_ASPECT_WIDESCREEN_400x240 && !is_ortho) {
        /* Widen 4:3 horizontal FOV to 5:3 (400/240) without horizontal stretching */
        x_scale = (4.0f / 3.0f) / (400.0f / 240.0f); /* 0.8f */
    }

    /*
     * Transpose DS row-vector matrix (v' = v * P) into column-vector rows
     * (v' = P^T * v) for PICA200 `dp4 outpos.i, mvp[i], v`:
     */
    for (int r = 0; r < 4; r++) {
        out_rows[r][0] = p[0 * 4 + r] * ((r == 0) ? x_scale : 1.0f);
        out_rows[r][1] = p[1 * 4 + r] * ((r == 0) ? x_scale : 1.0f);
        out_rows[r][2] = p[2 * 4 + r] * ((r == 0) ? x_scale : 1.0f);
        out_rows[r][3] = p[3 * 4 + r] * ((r == 0) ? x_scale : 1.0f);
    }
}

void bifrost_gx_get_pica_projection(
    const BifrostGxState *st,
    BifrostAspectMode aspect,
    float out_rows[4][4]
) {
    bifrost_gx_build_pica_projection(&st->proj_curr, aspect, out_rows);
}

/* =========================================================================
 * Packed GXFIFO Stream Builder Implementation
 * ========================================================================= */

void bifrost_gxw_init(BifrostGxWriter *w, uint32_t *buf, size_t cap_words) {
    w->buf = buf;
    w->cap = cap_words;
    w->len = 0;
    w->pack_idx = 0;
    w->pack_slot = 4; /* Force new command-pack word on first emit */
}

void bifrost_gxw_flush_pack(BifrostGxWriter *w) {
    w->pack_slot = 4;
}

void bifrost_gxw_cmd(BifrostGxWriter *w, uint8_t cmd, const uint32_t *params, size_t param_count) {
    if (!w || !w->buf) return;

    /*
     * On DS hardware, if a packed word holds multiple commands, ALL parameter
     * words follow the single command-pack word sequentially.
     */
    if (w->pack_slot >= 4u) {
        if (w->len + 1u + param_count > w->cap) return;
        w->pack_idx = w->len;
        w->buf[w->len++] = 0u;
        w->pack_slot = 0u;
    } else {
        if (w->len + param_count > w->cap) return;
    }

    w->buf[w->pack_idx] |= ((uint32_t)cmd) << (w->pack_slot * 8u);
    w->pack_slot++;

    for (size_t i = 0; i < param_count; i++) {
        w->buf[w->len++] = params[i];
    }
}

void bifrost_gxw_mtx_mode(BifrostGxWriter *w, uint32_t mode) {
    bifrost_gxw_cmd(w, GX_CMD_MTX_MODE, &mode, 1);
}

void bifrost_gxw_mtx_push(BifrostGxWriter *w) {
    bifrost_gxw_cmd(w, GX_CMD_MTX_PUSH, NULL, 0);
}

void bifrost_gxw_mtx_pop(BifrostGxWriter *w, int32_t count) {
    uint32_t p = (uint32_t)(count & 0x3F);
    bifrost_gxw_cmd(w, GX_CMD_MTX_POP, &p, 1);
}

void bifrost_gxw_mtx_identity(BifrostGxWriter *w) {
    bifrost_gxw_cmd(w, GX_CMD_MTX_IDENTITY, NULL, 0);
}

void bifrost_gxw_mtx_perspective(BifrostGxWriter *w, float fov_y_deg, float aspect, float z_near, float z_far) {
    float f = 1.0f / tanf((fov_y_deg * (float)M_PI / 180.0f) * 0.5f);
    float nf = 1.0f / (z_near - z_far);

    int32_t m[16];
    memset(m, 0, sizeof(m));
    m[0]  = BIFROST_FLOAT_TO_FX32(f / aspect);
    m[5]  = BIFROST_FLOAT_TO_FX32(f);
    m[10] = BIFROST_FLOAT_TO_FX32((z_far + z_near) * nf);
    m[11] = BIFROST_FLOAT_TO_FX32(-1.0f);
    m[14] = BIFROST_FLOAT_TO_FX32(2.0f * z_far * z_near * nf);

    bifrost_gxw_cmd(w, GX_CMD_MTX_LOAD_4x4, (const uint32_t *)m, 16);
}

void bifrost_gxw_mtx_trans(BifrostGxWriter *w, float x, float y, float z) {
    uint32_t p[3] = {
        (uint32_t)BIFROST_FLOAT_TO_FX32(x),
        (uint32_t)BIFROST_FLOAT_TO_FX32(y),
        (uint32_t)BIFROST_FLOAT_TO_FX32(z)
    };
    bifrost_gxw_cmd(w, GX_CMD_MTX_TRANS, p, 3);
}

void bifrost_gxw_mtx_scale(BifrostGxWriter *w, float x, float y, float z) {
    uint32_t p[3] = {
        (uint32_t)BIFROST_FLOAT_TO_FX32(x),
        (uint32_t)BIFROST_FLOAT_TO_FX32(y),
        (uint32_t)BIFROST_FLOAT_TO_FX32(z)
    };
    bifrost_gxw_cmd(w, GX_CMD_MTX_SCALE, p, 3);
}

static void emit_rot_axis_3x3(BifrostGxWriter *w, int axis, float deg) {
    if (deg == 0.0f) return;
    float rad = deg * ((float)M_PI / 180.0f);
    float c = cosf(rad);
    float s = sinf(rad);
    int32_t m[9];
    /* Row-vector rotation matching glRotatef(deg, axis) */
    if (axis == 0) { /* X */
        m[0] = BIFROST_FX32_ONE; m[1] = 0;                        m[2] = 0;
        m[3] = 0;                m[4] = BIFROST_FLOAT_TO_FX32(c);  m[5] = BIFROST_FLOAT_TO_FX32(s);
        m[6] = 0;                m[7] = BIFROST_FLOAT_TO_FX32(-s); m[8] = BIFROST_FLOAT_TO_FX32(c);
    } else if (axis == 1) { /* Y */
        m[0] = BIFROST_FLOAT_TO_FX32(c); m[1] = 0;                m[2] = BIFROST_FLOAT_TO_FX32(-s);
        m[3] = 0;                        m[4] = BIFROST_FX32_ONE; m[5] = 0;
        m[6] = BIFROST_FLOAT_TO_FX32(s); m[7] = 0;                m[8] = BIFROST_FLOAT_TO_FX32(c);
    } else { /* Z */
        m[0] = BIFROST_FLOAT_TO_FX32(c);  m[1] = BIFROST_FLOAT_TO_FX32(s); m[2] = 0;
        m[3] = BIFROST_FLOAT_TO_FX32(-s); m[4] = BIFROST_FLOAT_TO_FX32(c); m[5] = 0;
        m[6] = 0;                         m[7] = 0;                        m[8] = BIFROST_FX32_ONE;
    }
    bifrost_gxw_cmd(w, GX_CMD_MTX_MULT_3x3, (const uint32_t *)m, 9);
}

void bifrost_gxw_mtx_rot_xyz_deg(BifrostGxWriter *w, float rx_deg, float ry_deg, float rz_deg) {
    emit_rot_axis_3x3(w, 0, rx_deg);
    emit_rot_axis_3x3(w, 1, ry_deg);
    emit_rot_axis_3x3(w, 2, rz_deg);
}

void bifrost_gxw_polygon_attr(BifrostGxWriter *w, uint32_t attr) {
    bifrost_gxw_cmd(w, GX_CMD_POLYGON_ATTR, &attr, 1);
}

void bifrost_gxw_teximage_param(BifrostGxWriter *w, uint32_t param) {
    bifrost_gxw_cmd(w, GX_CMD_TEXIMAGE_PARAM, &param, 1);
}

void bifrost_gxw_pltt_base(BifrostGxWriter *w, uint32_t pltt_base) {
    bifrost_gxw_cmd(w, GX_CMD_PLTT_BASE, &pltt_base, 1);
}

void bifrost_gxw_texcoord(BifrostGxWriter *w, float s_texels, float t_texels) {
    int32_t s_fx = (int32_t)(s_texels * 16.0f);
    int32_t t_fx = (int32_t)(t_texels * 16.0f);
    if (s_fx < -32768) s_fx = -32768;
    if (s_fx >  32767) s_fx =  32767;
    if (t_fx < -32768) t_fx = -32768;
    if (t_fx >  32767) t_fx =  32767;
    uint32_t p = ((uint32_t)(uint16_t)s_fx) | (((uint32_t)(uint16_t)t_fx) << 16u);
    bifrost_gxw_cmd(w, GX_CMD_TEXCOORD, &p, 1);
}

static inline uint32_t pack_s10_512(float v) {
    int32_t s = (int32_t)(v * 512.0f);
    if (s < -512) s = -512;
    if (s >  511) s =  511;
    return (uint32_t)(s & 0x3FF);
}

void bifrost_gxw_normal(BifrostGxWriter *w, float nx, float ny, float nz) {
    uint32_t p = pack_s10_512(nx) | (pack_s10_512(ny) << 10u) | (pack_s10_512(nz) << 20u);
    bifrost_gxw_cmd(w, GX_CMD_NORMAL, &p, 1);
}

void bifrost_gxw_dif_amb(BifrostGxWriter *w, uint16_t dif_bgr555, uint16_t amb_bgr555, bool set_vtx_color) {
    uint32_t p = ((uint32_t)(dif_bgr555 & 0x7FFFu)) |
                 (set_vtx_color ? (1u << 15u) : 0u) |
                 (((uint32_t)(amb_bgr555 & 0x7FFFu)) << 16u);
    bifrost_gxw_cmd(w, GX_CMD_DIF_AMB, &p, 1);
}

void bifrost_gxw_spe_emi(BifrostGxWriter *w, uint16_t spe_bgr555, uint16_t emi_bgr555, bool use_shininess) {
    uint32_t p = ((uint32_t)(spe_bgr555 & 0x7FFFu)) |
                 (use_shininess ? (1u << 15u) : 0u) |
                 (((uint32_t)(emi_bgr555 & 0x7FFFu)) << 16u);
    bifrost_gxw_cmd(w, GX_CMD_SPE_EMI, &p, 1);
}

void bifrost_gxw_light_vector(BifrostGxWriter *w, uint32_t light_idx, float lx, float ly, float lz) {
    uint32_t p = pack_s10_512(lx) | (pack_s10_512(ly) << 10u) | (pack_s10_512(lz) << 20u) |
                 ((light_idx & 3u) << 30u);
    bifrost_gxw_cmd(w, GX_CMD_LIGHT_VECTOR, &p, 1);
}

void bifrost_gxw_light_color(BifrostGxWriter *w, uint32_t light_idx, uint16_t bgr555) {
    uint32_t p = ((uint32_t)(bgr555 & 0x7FFFu)) | ((light_idx & 3u) << 30u);
    bifrost_gxw_cmd(w, GX_CMD_LIGHT_COLOR, &p, 1);
}

void bifrost_gxw_shininess(BifrostGxWriter *w, const uint8_t table[128]) {
    if (!table) return;
    uint32_t words[32];
    for (int i = 0; i < 32; i++) {
        words[i] = ((uint32_t)table[i * 4 + 0]) |
                   ((uint32_t)table[i * 4 + 1] << 8u) |
                   ((uint32_t)table[i * 4 + 2] << 16u) |
                   ((uint32_t)table[i * 4 + 3] << 24u);
    }
    bifrost_gxw_cmd(w, GX_CMD_SHININESS, words, 32);
}

void bifrost_gxw_begin(BifrostGxWriter *w, uint32_t prim_type) {
    bifrost_gxw_cmd(w, GX_CMD_BEGIN_VTXS, &prim_type, 1);
}

void bifrost_gxw_end(BifrostGxWriter *w) {
    bifrost_gxw_cmd(w, GX_CMD_END_VTXS, NULL, 0);
}

void bifrost_gxw_color_rgb8(BifrostGxWriter *w, uint8_t r, uint8_t g, uint8_t b) {
    uint32_t rgb5 = ((uint32_t)(r >> 3)) | (((uint32_t)(g >> 3)) << 5) | (((uint32_t)(b >> 3)) << 10);
    bifrost_gxw_cmd(w, GX_CMD_COLOR, &rgb5, 1);
}

void bifrost_gxw_vtx16(BifrostGxWriter *w, float x, float y, float z) {
    uint16_t vx = (uint16_t)BIFROST_FLOAT_TO_V16(x);
    uint16_t vy = (uint16_t)BIFROST_FLOAT_TO_V16(y);
    uint16_t vz = (uint16_t)BIFROST_FLOAT_TO_V16(z);
    uint32_t p[2] = {
        ((uint32_t)vx) | (((uint32_t)vy) << 16),
        (uint32_t)vz
    };
    bifrost_gxw_cmd(w, GX_CMD_VTX_16, p, 2);
}

static inline int32_t clamp_s10(int32_t v) {
    if (v < -512) return -512;
    if (v >  511) return  511;
    return v;
}

void bifrost_gxw_vtx_diff(BifrostGxWriter *w, float dx, float dy, float dz) {
    /* DS VTX_DIFF uses 10-bit signed deltas in 1/4096 units (range ~ +-0.125) */
    uint32_t ix = (uint32_t)(clamp_s10((int32_t)(dx * 4096.0f)) & 0x3FF);
    uint32_t iy = (uint32_t)(clamp_s10((int32_t)(dy * 4096.0f)) & 0x3FF);
    uint32_t iz = (uint32_t)(clamp_s10((int32_t)(dz * 4096.0f)) & 0x3FF);
    uint32_t p = ix | (iy << 10) | (iz << 20);
    bifrost_gxw_cmd(w, GX_CMD_VTX_DIFF, &p, 1);
}

void bifrost_gxw_swap_buffers(BifrostGxWriter *w, uint32_t flags) {
    bifrost_gxw_cmd(w, GX_CMD_SWAP_BUFFERS, &flags, 1);
    bifrost_gxw_flush_pack(w);
}
