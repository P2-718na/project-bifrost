#include "bifrost_gxfifo.h"
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static void mtx_set_identity(BifrostMtx4x4 *mtx) {
    memset(mtx->m, 0, sizeof(mtx->m));
    mtx->m[0]  = 1.0f;
    mtx->m[5]  = 1.0f;
    mtx->m[10] = 1.0f;
    mtx->m[15] = 1.0f;
}

static void mtx3_set_identity(BifrostMtx3x3 *mtx) {
    memset(mtx->m, 0, sizeof(mtx->m));
    mtx->m[0] = 1.0f;
    mtx->m[4] = 1.0f;
    mtx->m[8] = 1.0f;
}

static void mtx3_from_4x4(BifrostMtx3x3 *dst, const BifrostMtx4x4 *src) {
    for (int r = 0; r < 3; r++) {
        dst->m[r * 3 + 0] = src->m[r * 4 + 0];
        dst->m[r * 3 + 1] = src->m[r * 4 + 1];
        dst->m[r * 3 + 2] = src->m[r * 4 + 2];
    }
}

static void mtx3_pre_multiply(BifrostMtx3x3 *curr, const BifrostMtx3x3 *local) {
    BifrostMtx3x3 res;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            res.m[r * 3 + c] =
                local->m[r * 3 + 0] * curr->m[0 * 3 + c] +
                local->m[r * 3 + 1] * curr->m[1 * 3 + c] +
                local->m[r * 3 + 2] * curr->m[2 * 3 + c];
        }
    }
    *curr = res;
}

_Static_assert(sizeof(BifrostTriVertex) == 24u, "BifrostTriVertex must be 24 bytes");

static inline float clamp01(float v) {
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

static inline uint8_t c5_to_u8(uint32_t c5) {
    c5 &= 0x1Fu;
    return (uint8_t)((c5 << 3u) | (c5 >> 2u));
}

static inline uint8_t f01_to_u8(float v) {
    int32_t iv = (int32_t)(v * 255.0f + 0.5f);
    if (iv < 0) return 0u;
    if (iv > 255) return 255u;
    return (uint8_t)iv;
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
    st->cur_a = (alpha5 == 0u) ? 1.0f : ((float)alpha5 * (1.0f / 31.0f));
    st->cur_a8 = (alpha5 == 0u) ? 255u : c5_to_u8(alpha5);
}

/*
 * DS hardware matrix multiplication:
 * In DS row-vector convention (v' = v * Current), pushing a local transform L
 * pre-multiplies L onto Current: Current_new = L * Current_old
 * (identical in memory to column-major OpenGL glMultMatrixf: C_col * L_col).
 */
static void mtx_pre_multiply(BifrostMtx4x4 *curr, const BifrostMtx4x4 *local) {
    BifrostMtx4x4 res;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            res.m[r * 4 + c] =
                local->m[r * 4 + 0] * curr->m[0 * 4 + c] +
                local->m[r * 4 + 1] * curr->m[1 * 4 + c] +
                local->m[r * 4 + 2] * curr->m[2 * 4 + c] +
                local->m[r * 4 + 3] * curr->m[3 * 4 + c];
        }
    }
    *curr = res;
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
    st->cur_r = 1.0f;
    st->cur_g = 1.0f;
    st->cur_b = 1.0f;
    st->cur_a = 1.0f;
    st->cur_r8 = 255u;
    st->cur_g8 = 255u;
    st->cur_b8 = 255u;
    st->cur_a8 = 255u;
    st->inv_tex_w = 1.0f;
    st->inv_tex_h = 1.0f;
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

typedef struct {
    BifrostDrawBatch *batches;
    size_t            max_batches;
    size_t            count;
    uint32_t          proj_gen;
    uint32_t          last_batch_proj_gen;
} BatchSink;

static void emit_tri(
    BifrostGxState *st,
    BifrostTriVertex *out_tris,
    size_t max_verts,
    size_t *out_count,
    BatchSink *sink,
    const BifrostTriVertex *a,
    const BifrostTriVertex *b,
    const BifrostTriVertex *c
) {
    if (*out_count + 3u > max_verts) {
        return;
    }

    size_t start = *out_count;
    out_tris[start + 0u] = *a;
    out_tris[start + 1u] = *b;
    out_tris[start + 2u] = *c;
    *out_count = start + 3u;

    if (sink && sink->batches && sink->max_batches > 0u) {
        if (sink->count > 0u) {
            BifrostDrawBatch *prev = &sink->batches[sink->count - 1u];
            if (prev->teximage_param == st->teximage_param &&
                prev->pltt_base      == st->pltt_base &&
                prev->polygon_attr   == st->polygon_attr &&
                sink->last_batch_proj_gen == sink->proj_gen &&
                (prev->first_vert + prev->vert_count) == (uint32_t)start) {
                prev->vert_count += 3u;
                return;
            }
        }
        if (sink->count < sink->max_batches) {
            BifrostDrawBatch *nb = &sink->batches[sink->count++];
            nb->first_vert     = (uint32_t)start;
            nb->vert_count     = 3u;
            nb->teximage_param = st->teximage_param;
            nb->pltt_base      = st->pltt_base;
            nb->polygon_attr   = st->polygon_attr;
            nb->proj           = st->proj_curr;
            sink->last_batch_proj_gen = sink->proj_gen;
        }
    }
}

static void submit_current_vertex(
    BifrostGxState *st,
    BifrostTriVertex *out_tris,
    size_t max_verts,
    size_t *out_count,
    BatchSink *sink
) {
    if (!st->in_begin) {
        return;
    }

    /* Transform local vertex into View Space by active Position (ModelView) matrix */
    const float *m = st->pos_curr.m;
    const float lx = st->cur_x;
    const float ly = st->cur_y;
    const float lz = st->cur_z;

    float u_out = st->cur_u;
    float v_out = st->cur_v;
    uint32_t tex_fmt = (st->teximage_param >> 26u) & 7u;
    if (tex_fmt != 0u) {
        uint32_t coord_mode = (st->teximage_param >> 30u) & 3u;
        float u_tx = st->cur_u;
        float v_tx = st->cur_v;
        if (coord_mode == 1u) {
            const float *tm = st->tex_curr.m;
            u_tx = st->raw_u * tm[0] + st->raw_v * tm[4] + tm[8]  + tm[12];
            v_tx = st->raw_u * tm[1] + st->raw_v * tm[5] + tm[9]  + tm[13];
        } else if (coord_mode == 3u) {
            const float *tm = st->tex_curr.m;
            u_tx = st->raw_u + (lx * tm[0] + ly * tm[4] + lz * tm[8]) * (1.0f / 16.0f);
            v_tx = st->raw_v + (lx * tm[1] + ly * tm[5] + lz * tm[9]) * (1.0f / 16.0f);
        }
        u_out = u_tx * st->inv_tex_w;
        v_out = v_tx * st->inv_tex_h;
    }

    BifrostTriVertex tv;
    tv.x = lx * m[0] + ly * m[4] + lz * m[8]  + m[12];
    tv.y = lx * m[1] + ly * m[5] + lz * m[9]  + m[13];
    tv.z = lx * m[2] + ly * m[6] + lz * m[10] + m[14];
    tv.r = st->cur_r8;
    tv.g = st->cur_g8;
    tv.b = st->cur_b8;
    tv.a = st->cur_a8;
    tv.u = u_out;
    tv.v = v_out;

    uint32_t n = st->prim_vtx_count;

    switch (st->prim_type & 3u) {
        case GX_PRIM_TRIANGLES: {
            if (n < 2u) {
                st->staging[n] = tv;
            } else {
                st->staging[2] = tv;
                emit_tri(st, out_tris, max_verts, out_count, sink, &st->staging[0], &st->staging[1], &st->staging[2]);
                st->prim_vtx_count = 0u;
                return;
            }
            break;
        }
        case GX_PRIM_QUADS: {
            uint32_t slot = n & 3u;
            st->staging[slot] = tv;
            if (slot == 3u) {
                emit_tri(st, out_tris, max_verts, out_count, sink, &st->staging[0], &st->staging[1], &st->staging[2]);
                emit_tri(st, out_tris, max_verts, out_count, sink, &st->staging[0], &st->staging[2], &st->staging[3]);
            }
            break;
        }
        case GX_PRIM_TRI_STRIP: {
            if (n < 2u) {
                st->staging[n] = tv;
            } else {
                if ((n & 1u) == 0u) {
                    emit_tri(st, out_tris, max_verts, out_count, sink, &st->staging[0], &st->staging[1], &tv);
                } else {
                    emit_tri(st, out_tris, max_verts, out_count, sink, &st->staging[1], &st->staging[0], &tv);
                }
                st->staging[0] = st->staging[1];
                st->staging[1] = tv;
            }
            break;
        }
        case GX_PRIM_QUAD_STRIP: {
            if (n < 3u) {
                st->staging[n] = tv;
            } else if ((n & 1u) == 1u) {
                /* Pair (v0=staging[0], v1=staging[1]) with (v2=staging[2], v3=tv) */
                emit_tri(st, out_tris, max_verts, out_count, sink, &st->staging[0], &st->staging[1], &tv);
                emit_tri(st, out_tris, max_verts, out_count, sink, &st->staging[0], &tv, &st->staging[2]);
                st->staging[0] = st->staging[2];
                st->staging[1] = tv;
            } else {
                st->staging[2] = tv;
            }
            break;
        }
    }

    st->prim_vtx_count = n + 1u;
}

static inline float sign_extend_10bit(uint32_t raw10, float scale) {
    int32_t s = (int32_t)(raw10 & 0x3FFu);
    if (s & 0x200) {
        s -= 0x400;
    }
    return (float)s * scale;
}

static void execute_single_cmd(
    BifrostGxState *st,
    uint8_t cmd,
    const uint32_t *p,
    BifrostTriVertex *out_tris,
    size_t max_verts,
    size_t *out_count,
    BatchSink *sink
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
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION) {
                st->proj_curr = st->proj_store;
                if (sink) sink->proj_gen++;
            } else if ((st->mtx_mode & 3u) == GX_MTX_MODE_TEXTURE) {
                st->tex_curr = st->tex_store;
            } else {
                /* 6-bit signed pop offset on DS hardware */
                int32_t pop_n = (int32_t)(p[0] & 0x3Fu);
                if (pop_n & 0x20) pop_n -= 0x40;
                int32_t target = (int32_t)st->pos_sp - pop_n;
                if (target < 0) target = 0;
                if (target >= (int32_t)BIFROST_MV_STACK_DEPTH) target = (int32_t)BIFROST_MV_STACK_DEPTH - 1;
                st->pos_sp = (uint32_t)target;
                st->pos_curr = st->pos_stack[st->pos_sp];
                st->vec_curr = st->vec_stack[st->pos_sp];
            }
            break;
        }

        case GX_CMD_MTX_STORE:
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION) {
                st->proj_store = st->proj_curr;
            } else if ((st->mtx_mode & 3u) == GX_MTX_MODE_TEXTURE) {
                st->tex_store = st->tex_curr;
            } else {
                uint32_t idx = p[0] & 0x1Fu;
                st->pos_stack[idx] = st->pos_curr;
                st->vec_stack[idx] = st->vec_curr;
            }
            break;

        case GX_CMD_MTX_RESTORE:
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION) {
                st->proj_curr = st->proj_store;
                if (sink) sink->proj_gen++;
            } else if ((st->mtx_mode & 3u) == GX_MTX_MODE_TEXTURE) {
                st->tex_curr = st->tex_store;
            } else {
                uint32_t idx = p[0] & 0x1Fu;
                st->pos_curr = st->pos_stack[idx];
                st->vec_curr = st->vec_stack[idx];
            }
            break;

        case GX_CMD_MTX_IDENTITY:
            mtx_set_identity(active_mtx(st));
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION && sink) {
                sink->proj_gen++;
            } else if ((st->mtx_mode & 3u) == GX_MTX_MODE_POS_VECTOR) {
                mtx3_set_identity(&st->vec_curr);
            }
            break;

        case GX_CMD_MTX_LOAD_4x4: {
            BifrostMtx4x4 *dst = active_mtx(st);
            for (int i = 0; i < 16; i++) {
                dst->m[i] = BIFROST_FX32_TO_FLOAT((int32_t)p[i]);
            }
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION && sink) {
                sink->proj_gen++;
            } else if ((st->mtx_mode & 3u) == GX_MTX_MODE_POS_VECTOR) {
                mtx3_from_4x4(&st->vec_curr, dst);
            }
            break;
        }

        case GX_CMD_MTX_LOAD_4x3: {
            BifrostMtx4x4 *dst = active_mtx(st);
            mtx_set_identity(dst);
            for (int r = 0; r < 4; r++) {
                dst->m[r * 4 + 0] = BIFROST_FX32_TO_FLOAT((int32_t)p[r * 3 + 0]);
                dst->m[r * 4 + 1] = BIFROST_FX32_TO_FLOAT((int32_t)p[r * 3 + 1]);
                dst->m[r * 4 + 2] = BIFROST_FX32_TO_FLOAT((int32_t)p[r * 3 + 2]);
            }
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION && sink) {
                sink->proj_gen++;
            } else if ((st->mtx_mode & 3u) == GX_MTX_MODE_POS_VECTOR) {
                mtx3_from_4x4(&st->vec_curr, dst);
            }
            break;
        }

        case GX_CMD_MTX_MULT_4x4: {
            BifrostMtx4x4 loc;
            for (int i = 0; i < 16; i++) {
                loc.m[i] = BIFROST_FX32_TO_FLOAT((int32_t)p[i]);
            }
            mtx_pre_multiply(active_mtx(st), &loc);
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION && sink) {
                sink->proj_gen++;
            } else if ((st->mtx_mode & 3u) == GX_MTX_MODE_POS_VECTOR) {
                BifrostMtx3x3 loc3;
                mtx3_from_4x4(&loc3, &loc);
                mtx3_pre_multiply(&st->vec_curr, &loc3);
            }
            break;
        }

        case GX_CMD_MTX_MULT_4x3: {
            BifrostMtx4x4 loc;
            mtx_set_identity(&loc);
            for (int r = 0; r < 4; r++) {
                loc.m[r * 4 + 0] = BIFROST_FX32_TO_FLOAT((int32_t)p[r * 3 + 0]);
                loc.m[r * 4 + 1] = BIFROST_FX32_TO_FLOAT((int32_t)p[r * 3 + 1]);
                loc.m[r * 4 + 2] = BIFROST_FX32_TO_FLOAT((int32_t)p[r * 3 + 2]);
            }
            mtx_pre_multiply(active_mtx(st), &loc);
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION && sink) {
                sink->proj_gen++;
            } else if ((st->mtx_mode & 3u) == GX_MTX_MODE_POS_VECTOR) {
                BifrostMtx3x3 loc3;
                mtx3_from_4x4(&loc3, &loc);
                mtx3_pre_multiply(&st->vec_curr, &loc3);
            }
            break;
        }

        case GX_CMD_MTX_MULT_3x3: {
            BifrostMtx4x4 loc;
            mtx_set_identity(&loc);
            for (int r = 0; r < 3; r++) {
                loc.m[r * 4 + 0] = BIFROST_FX32_TO_FLOAT((int32_t)p[r * 3 + 0]);
                loc.m[r * 4 + 1] = BIFROST_FX32_TO_FLOAT((int32_t)p[r * 3 + 1]);
                loc.m[r * 4 + 2] = BIFROST_FX32_TO_FLOAT((int32_t)p[r * 3 + 2]);
            }
            mtx_pre_multiply(active_mtx(st), &loc);
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION && sink) {
                sink->proj_gen++;
            } else if ((st->mtx_mode & 3u) == GX_MTX_MODE_POS_VECTOR) {
                BifrostMtx3x3 loc3;
                mtx3_from_4x4(&loc3, &loc);
                mtx3_pre_multiply(&st->vec_curr, &loc3);
            }
            break;
        }

        case GX_CMD_MTX_SCALE: {
            BifrostMtx4x4 loc;
            mtx_set_identity(&loc);
            loc.m[0]  = BIFROST_FX32_TO_FLOAT((int32_t)p[0]);
            loc.m[5]  = BIFROST_FX32_TO_FLOAT((int32_t)p[1]);
            loc.m[10] = BIFROST_FX32_TO_FLOAT((int32_t)p[2]);
            mtx_pre_multiply(active_mtx(st), &loc);
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION && sink) {
                sink->proj_gen++;
            }
            break;
        }

        case GX_CMD_MTX_TRANS: {
            BifrostMtx4x4 loc;
            mtx_set_identity(&loc);
            loc.m[12] = BIFROST_FX32_TO_FLOAT((int32_t)p[0]);
            loc.m[13] = BIFROST_FX32_TO_FLOAT((int32_t)p[1]);
            loc.m[14] = BIFROST_FX32_TO_FLOAT((int32_t)p[2]);
            mtx_pre_multiply(active_mtx(st), &loc);
            if ((st->mtx_mode & 3u) == GX_MTX_MODE_PROJECTION && sink) {
                sink->proj_gen++;
            }
            break;
        }

        case GX_CMD_COLOR: {
            uint32_t c = p[0];
            st->cur_r = (float)(c & 0x1Fu) * (1.0f / 31.0f);
            st->cur_g = (float)((c >> 5) & 0x1Fu) * (1.0f / 31.0f);
            st->cur_b = (float)((c >> 10) & 0x1Fu) * (1.0f / 31.0f);
            st->cur_r8 = c5_to_u8(c);
            st->cur_g8 = c5_to_u8(c >> 5u);
            st->cur_b8 = c5_to_u8(c >> 10u);
            break;
        }

        case GX_CMD_NORMAL: {
            float nx = sign_extend_10bit(p[0],       1.0f / 512.0f);
            float ny = sign_extend_10bit(p[0] >> 10, 1.0f / 512.0f);
            float nz = sign_extend_10bit(p[0] >> 20, 1.0f / 512.0f);

            /* TexCoord transform mode 2 (Normal source) */
            if (((st->teximage_param >> 30u) & 3u) == 2u) {
                const float *tm = st->tex_curr.m;
                st->cur_u = st->raw_u + (nx * tm[0] + ny * tm[4] + nz * tm[8]) * (1.0f / 16.0f);
                st->cur_v = st->raw_v + (nx * tm[1] + ny * tm[5] + nz * tm[9]) * (1.0f / 16.0f);
            }

            uint32_t attr = st->in_begin ? st->polygon_attr : st->pending_polygon_attr;
            uint32_t light_mask = attr & 0x0Fu;
            float acc_r = st->mat_emi[0];
            float acc_g = st->mat_emi[1];
            float acc_b = st->mat_emi[2];

            if (light_mask != 0u) {
                /* Transform normal by active 3x3 Direction/Vector matrix */
                const float *vm = st->vec_curr.m;
                float tnx = nx * vm[0] + ny * vm[3] + nz * vm[6];
                float tny = nx * vm[1] + ny * vm[4] + nz * vm[7];
                float tnz = nx * vm[2] + ny * vm[5] + nz * vm[8];

                for (uint32_t i = 0u; i < 4u; i++) {
                    if ((light_mask & (1u << i)) == 0u) {
                        continue;
                    }
                    const float *ld = st->light_dir[i];
                    const float *lh = st->light_half[i];
                    const float *lc = st->light_color[i];

                    float diff = clamp01(-(ld[0] * tnx + ld[1] * tny + ld[2] * tnz));
                    float spec_dot = clamp01(-(lh[0] * tnx + lh[1] * tny + lh[2] * tnz));
                    float spec = spec_dot * spec_dot;
                    if (st->use_shininess) {
                        int idx = (int)(spec * 128.0f);
                        if (idx < 0) idx = 0;
                        if (idx > 127) idx = 127;
                        spec = (float)st->shininess[idx] * (1.0f / 255.0f);
                    }

                    acc_r += lc[0] * (st->mat_dif[0] * diff + st->mat_spe[0] * spec + st->mat_amb[0]);
                    acc_g += lc[1] * (st->mat_dif[1] * diff + st->mat_spe[1] * spec + st->mat_amb[1]);
                    acc_b += lc[2] * (st->mat_dif[2] * diff + st->mat_spe[2] * spec + st->mat_amb[2]);
                }
            }

            st->cur_r = clamp01(acc_r);
            st->cur_g = clamp01(acc_g);
            st->cur_b = clamp01(acc_b);
            st->cur_r8 = f01_to_u8(st->cur_r);
            st->cur_g8 = f01_to_u8(st->cur_g);
            st->cur_b8 = f01_to_u8(st->cur_b);
            break;
        }

        case GX_CMD_TEXCOORD: {
            int16_t s_fx = (int16_t)(p[0] & 0xFFFFu);
            int16_t t_fx = (int16_t)((p[0] >> 16) & 0xFFFFu);
            st->raw_u = (float)s_fx * (1.0f / 16.0f);
            st->raw_v = (float)t_fx * (1.0f / 16.0f);
            st->cur_u = st->raw_u;
            st->cur_v = st->raw_v;
            break;
        }

        case GX_CMD_VTX_16: {
            int16_t vx = (int16_t)(p[0] & 0xFFFFu);
            int16_t vy = (int16_t)((p[0] >> 16) & 0xFFFFu);
            int16_t vz = (int16_t)(p[1] & 0xFFFFu);
            st->cur_x = (float)vx * (1.0f / 4096.0f);
            st->cur_y = (float)vy * (1.0f / 4096.0f);
            st->cur_z = (float)vz * (1.0f / 4096.0f);
            submit_current_vertex(st, out_tris, max_verts, out_count, sink);
            break;
        }

        case GX_CMD_VTX_10: {
            st->cur_x = sign_extend_10bit(p[0],       1.0f / 64.0f);
            st->cur_y = sign_extend_10bit(p[0] >> 10, 1.0f / 64.0f);
            st->cur_z = sign_extend_10bit(p[0] >> 20, 1.0f / 64.0f);
            submit_current_vertex(st, out_tris, max_verts, out_count, sink);
            break;
        }

        case GX_CMD_VTX_XY: {
            int16_t vx = (int16_t)(p[0] & 0xFFFFu);
            int16_t vy = (int16_t)((p[0] >> 16) & 0xFFFFu);
            st->cur_x = (float)vx * (1.0f / 4096.0f);
            st->cur_y = (float)vy * (1.0f / 4096.0f);
            submit_current_vertex(st, out_tris, max_verts, out_count, sink);
            break;
        }

        case GX_CMD_VTX_XZ: {
            int16_t vx = (int16_t)(p[0] & 0xFFFFu);
            int16_t vz = (int16_t)((p[0] >> 16) & 0xFFFFu);
            st->cur_x = (float)vx * (1.0f / 4096.0f);
            st->cur_z = (float)vz * (1.0f / 4096.0f);
            submit_current_vertex(st, out_tris, max_verts, out_count, sink);
            break;
        }

        case GX_CMD_VTX_YZ: {
            int16_t vy = (int16_t)(p[0] & 0xFFFFu);
            int16_t vz = (int16_t)((p[0] >> 16) & 0xFFFFu);
            st->cur_y = (float)vy * (1.0f / 4096.0f);
            st->cur_z = (float)vz * (1.0f / 4096.0f);
            submit_current_vertex(st, out_tris, max_verts, out_count, sink);
            break;
        }

        case GX_CMD_VTX_DIFF: {
            st->cur_x += sign_extend_10bit(p[0],       1.0f / 4096.0f);
            st->cur_y += sign_extend_10bit(p[0] >> 10, 1.0f / 4096.0f);
            st->cur_z += sign_extend_10bit(p[0] >> 20, 1.0f / 4096.0f);
            submit_current_vertex(st, out_tris, max_verts, out_count, sink);
            break;
        }

        case GX_CMD_POLYGON_ATTR:
            st->pending_polygon_attr = p[0];
            if (!st->in_begin) {
                latch_polygon_attr(st, p[0]);
            }
            break;

        case GX_CMD_TEXIMAGE_PARAM:
            st->teximage_param = p[0];
            st->inv_tex_w = k_inv_tex_dim[(p[0] >> 20u) & 7u];
            st->inv_tex_h = k_inv_tex_dim[(p[0] >> 23u) & 7u];
            break;

        case GX_CMD_PLTT_BASE:
            st->pltt_base = p[0];
            break;

        case GX_CMD_DIF_AMB:
            unpack_bgr555(p[0], st->mat_dif);
            unpack_bgr555(p[0] >> 16u, st->mat_amb);
            if ((p[0] & (1u << 15u)) != 0u) {
                st->cur_r = st->mat_dif[0];
                st->cur_g = st->mat_dif[1];
                st->cur_b = st->mat_dif[2];
                st->cur_r8 = c5_to_u8(p[0]);
                st->cur_g8 = c5_to_u8(p[0] >> 5u);
                st->cur_b8 = c5_to_u8(p[0] >> 10u);
            }
            break;

        case GX_CMD_SPE_EMI:
            unpack_bgr555(p[0], st->mat_spe);
            unpack_bgr555(p[0] >> 16u, st->mat_emi);
            st->use_shininess = (p[0] & (1u << 15u)) != 0u;
            break;

        case GX_CMD_LIGHT_VECTOR: {
            uint32_t li = (p[0] >> 30u) & 3u;
            float lx = sign_extend_10bit(p[0],       1.0f / 512.0f);
            float ly = sign_extend_10bit(p[0] >> 10, 1.0f / 512.0f);
            float lz = sign_extend_10bit(p[0] >> 20, 1.0f / 512.0f);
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
            break;
        }

        case GX_CMD_LIGHT_COLOR: {
            uint32_t li = (p[0] >> 30u) & 3u;
            unpack_bgr555(p[0], st->light_color[li]);
            break;
        }

        case GX_CMD_SHININESS:
            for (int i = 0; i < 32; i++) {
                uint32_t w = p[i];
                st->shininess[i * 4 + 0] = (uint8_t)(w & 0xFFu);
                st->shininess[i * 4 + 1] = (uint8_t)((w >> 8u) & 0xFFu);
                st->shininess[i * 4 + 2] = (uint8_t)((w >> 16u) & 0xFFu);
                st->shininess[i * 4 + 3] = (uint8_t)((w >> 24u) & 0xFFu);
            }
            break;

        case GX_CMD_BEGIN_VTXS:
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

static void execute_stream_internal(
    BifrostGxState *st,
    const uint32_t *words,
    size_t word_count,
    BifrostDlCache *dl_cache,
    BifrostTriVertex *out_tris,
    size_t max_tris_verts,
    size_t *out_count,
    BatchSink *sink,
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
                                dl_cache, out_tris, max_tris_verts,
                                out_count, sink, depth + 1
                            );
                        }
                    }
                }
            } else {
                execute_single_cmd(st, cmd, &words[idx], out_tris, max_tris_verts, out_count, sink);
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

    BatchSink sink;
    sink.batches             = out_batches;
    sink.max_batches         = max_batches;
    sink.count               = 0u;
    sink.proj_gen            = 0u;
    sink.last_batch_proj_gen = 0u;

    size_t out_count = 0;
    execute_stream_internal(st, words, word_count, dl_cache, out_tris, max_tris_verts, &out_count, &sink, 0);

    if (out_batch_count) {
        *out_batch_count = sink.count;
    }
    return out_count;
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

    BatchSink sink;
    sink.batches             = out_batches;
    sink.max_batches         = max_batches;
    sink.count               = cursor->batch_count;
    sink.proj_gen            = cursor->proj_gen;
    sink.last_batch_proj_gen = cursor->last_batch_proj_gen;

    size_t   out_count        = cursor->out_count;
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
                if (should_yield != NULL && cmds_since_check >= 32u) {
                    cmds_since_check = 0u;
                    if (should_yield(yield_user)) {
                        f->idx                      = idx;
                        f->rem                      = 0u;
                        cursor->out_count           = out_count;
                        cursor->batch_count         = sink.count;
                        cursor->proj_gen            = sink.proj_gen;
                        cursor->last_batch_proj_gen = sink.last_batch_proj_gen;
                        return false;
                    }
                }
                rem = cur_words[idx++];
            }
            while (rem != 0u) {
                uint8_t cmd = (uint8_t)(rem & 0xFFu);
                rem >>= 8u;
                if (cmd == GX_CMD_NOP) {
                    continue;
                }
                size_t nparams = (size_t)k_gx_cmd_param_lut[cmd];
                if (idx + nparams > cur_wc) {
                    idx = cur_wc;
                    rem = 0u;
                    break; /* Truncated stream guard */
                }
                if (cmd == GX_CMD_BIFROST_CALL_DL) {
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
                    execute_single_cmd(st, cmd, &cur_words[idx], out_tris, max_tris_verts, &out_count, &sink);
                    idx += nparams;
                    cmds_since_check++;
                }

                if (should_yield != NULL && cmds_since_check >= 32u) {
                    cmds_since_check = 0u;
                    if ((rem != 0u || idx < cur_wc || d > 0u) && should_yield(yield_user)) {
                        f->idx                      = idx;
                        f->rem                      = rem;
                        cursor->out_count           = out_count;
                        cursor->batch_count         = sink.count;
                        cursor->proj_gen            = sink.proj_gen;
                        cursor->last_batch_proj_gen = sink.last_batch_proj_gen;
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

    cursor->out_count           = out_count;
    cursor->batch_count         = sink.count;
    cursor->proj_gen            = sink.proj_gen;
    cursor->last_batch_proj_gen = sink.last_batch_proj_gen;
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
