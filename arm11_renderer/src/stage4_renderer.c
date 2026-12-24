/*
 * arm11_renderer/src/stage4_renderer.c
 *
 * Project Bifrost — Stage 4b Freestanding ARM11 GXFIFO 3D Software Renderer
 * Linked at live executable VMA 0x0012F000 (copied from .rodata 0x00394000
 * and flushed via svc 0x7A at boot before 0x00300000 is unmapped).
 *
 * Hooked at TwlBg_n3ds inner 0x00106090 (inside nngxSwapBuffers 0x00105F78),
 * right after glFlush + nngxWaitCmdlistDone and before PDC0/PDC1 buffer flip.
 *
 * Zero writable .data/.bss sections: all mutable state lives in TwlBg's
 * boot-zeroed RW AXI WRAM region (0x00202040..0x0023ADFF), keeping
 * 0x00202000..0x0020203F reserved for the 0x00100620 RTCom + PEEK32 debugger:
 *   0x00202040 : BifrostStage4Telemetry
 *   0x00203000 : uint32_t payload_words[1024]  (4 KB decoded GXFIFO stream)
 *   0x00204000 : BifrostGxState                (~2.4 KB)
 *   0x00206000 : BifrostTriVertex out_tris[512] (18 KB)
 *   0x0020C000 : uint16_t zbuf[400 * 240]      (192 KB column-major Z-buffer)
 */

#include <stdint.h>
#include <stddef.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"

#define TWLBG_ORIG_SWAP_FN_THUMB  0x001088C1u
#define LGYFB1_ACTIVE_VA_PTR      0x0012A5FCu
#define LGYFB1_FALLBACK_VA        0x1F3A8180u
#define BFR1_PAYLOAD_SCRATCH_VA   0x00203000u
#define BFR1_DECODE_TEMP_VA       0x0023B000u
#define BFR1_PAYLOAD_MAX_BYTES    4096u
#define BFR1_HOLD_FRAMES          6u

#define GX_STATE_VA               0x00204000u
#define TRI_BUF_VA                0x00206000u
#define MAX_TRI_VERTS             512u
#define ZBUF_VA                   0x0020C000u

#define SCREEN_W                  400u
#define SCREEN_H                  240u

typedef struct {
    volatile uint32_t swap_frames;      /* 0x00202040 */
    volatile uint32_t top_fb_va;        /* 0x00202044 */
    volatile uint32_t top_stride;       /* 0x00202048 */
    volatile uint32_t top_format;       /* 0x0020204C */
    volatile uint32_t bfr1_status;      /* 0x00202050 */
    volatile uint32_t bfr1_frame_id;    /* 0x00202054 */
    volatile uint32_t bfr1_flags_len;   /* 0x00202058 */
    volatile uint32_t bfr1_crc_ok_cnt;  /* 0x0020205C */
    volatile uint32_t bfr1_hold;        /* 0x00202060 */
    volatile uint32_t last_frame_id;    /* 0x00202064 */
    volatile uint32_t last_flags;       /* 0x00202068 */
    volatile uint32_t last_lgy_va;      /* 0x0020206C */
    volatile uint32_t tri_count;        /* 0x00202070 */
    volatile uint32_t last_payload_len; /* 0x00202074 */
} BifrostStage4Telemetry;

#define TELEM ((BifrostStage4Telemetry *)0x00202040u)

typedef void (*twlbg_swap_fn_t)(
    uint32_t screen,
    uint32_t buf_idx,
    uint32_t left_fb,
    uint32_t right_fb,
    uint32_t stride,
    uint32_t format,
    uint32_t active_idx
);

/* Freestanding memory helpers (required by bifrost_gxfifo.c with -nostdlib) */
void *memset(void *dst, int c, size_t n) {
    uint8_t b = (uint8_t)c;
    uint8_t *p = (uint8_t *)dst;
    if ((((uintptr_t)p & 3u) == 0u) && (n >= 4u)) {
        uint32_t w = (uint32_t)b;
        w |= w << 8u;
        w |= w << 16u;
        uint32_t *wp = (uint32_t *)p;
        size_t nw = n >> 2u;
        while (nw-- > 0u) {
            *wp++ = w;
        }
        p = (uint8_t *)wp;
        n &= 3u;
    }
    while (n-- > 0u) {
        *p++ = b;
    }
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u) && (n >= 4u)) {
        uint32_t *wd = (uint32_t *)d;
        const uint32_t *ws = (const uint32_t *)s;
        size_t nw = n >> 2u;
        while (nw-- > 0u) {
            *wd++ = *ws++;
        }
        d = (uint8_t *)wd;
        s = (const uint8_t *)ws;
        n &= 3u;
    }
    while (n-- > 0u) {
        *d++ = *s++;
    }
    return dst;
}

static inline uint32_t pdc_bpp(uint32_t fmt) {
    switch (fmt & 7u) {
        case 0u: return 4u; /* RGBA8  */
        case 1u: return 3u; /* BGR8   */
        default: return 2u; /* RGB565 / RGB5A1 / RGBA4 */
    }
}

static inline uint32_t pack_pixel_le(uint32_t fmt, uint8_t r, uint8_t g, uint8_t b) {
    switch (fmt & 7u) {
        case 0u: /* RGBA8 (GSP_RGBA8_OES: A=0xFF, B, G, R in LE bytes) */
            return 0xFFu | ((uint32_t)b << 8u) | ((uint32_t)g << 16u) | ((uint32_t)r << 24u);
        case 2u: /* RGB565 */
            return (uint32_t)(((r >> 3u) << 11u) | ((g >> 2u) << 5u) | (b >> 3u));
        case 3u: /* RGB5A1 */
            return (uint32_t)(((r >> 3u) << 11u) | ((g >> 3u) << 6u) | ((b >> 3u) << 1u) | 1u);
        case 4u: /* RGBA4 */
            return (uint32_t)(((r >> 4u) << 12u) | ((g >> 4u) << 8u) | ((b >> 4u) << 4u) | 0xFu);
        default:
            return 0u;
    }
}

static inline void write_px_raw(uint8_t *col_base, uint32_t row_inv, uint32_t fmt, uint32_t bpp,
                                uint8_t r, uint8_t g, uint8_t b) {
    uint8_t *p = col_base + row_inv * bpp;
    if (bpp == 4u) {
        *(uint32_t *)p = pack_pixel_le(fmt, r, g, b);
    } else if (bpp == 3u) {
        p[0] = b;
        p[1] = g;
        p[2] = r;
    } else {
        *(uint16_t *)p = (uint16_t)pack_pixel_le(fmt, r, g, b);
    }
}

/* Fills a full 240-pixel column using 32-bit word stores for uncached VRAM speed */
static void fill_col_solid(uint8_t *col, uint32_t bpp, uint32_t packed,
                           uint8_t r, uint8_t g, uint8_t b) {
    uint32_t *w = (uint32_t *)col;
    if (bpp == 4u) {
        for (uint32_t i = 0u; i < 240u; i++) {
            w[i] = packed;
        }
    } else if (bpp == 3u) {
        /* 240 BGR8 pixels = 720 bytes = 60 groups of 4 pixels (3 words each) */
        uint32_t w0 = (uint32_t)b | ((uint32_t)g << 8u) | ((uint32_t)r << 16u) | ((uint32_t)b << 24u);
        uint32_t w1 = (uint32_t)g | ((uint32_t)r << 8u) | ((uint32_t)b << 16u) | ((uint32_t)g << 24u);
        uint32_t w2 = (uint32_t)r | ((uint32_t)b << 8u) | ((uint32_t)g << 16u) | ((uint32_t)r << 24u);
        for (uint32_t i = 0u; i < 180u; i += 3u) {
            w[i + 0u] = w0;
            w[i + 1u] = w1;
            w[i + 2u] = w2;
        }
    } else {
        uint32_t pair = (packed & 0xFFFFu) | ((packed & 0xFFFFu) << 16u);
        for (uint32_t i = 0u; i < 120u; i++) {
            w[i] = pair;
        }
    }
}

typedef struct {
    float sx, sy, sz;
    float r, g, b;
} ScreenVert;

static inline float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint8_t clamp_u8_fp16(int32_t v) {
    int32_t c = v >> 16;
    if (c < 0) return 0u;
    if (c > 255) return 255u;
    return (uint8_t)c;
}

static void project_vertex(const BifrostTriVertex *in, const float proj[4][4],
                           float vp_x0, float vp_w, ScreenVert *out) {
    float cx = proj[0][0] * in->x + proj[0][1] * in->y + proj[0][2] * in->z + proj[0][3];
    float cy = proj[1][0] * in->x + proj[1][1] * in->y + proj[1][2] * in->z + proj[1][3];
    float cz = proj[2][0] * in->x + proj[2][1] * in->y + proj[2][2] * in->z + proj[2][3];
    float cw = proj[3][0] * in->x + proj[3][1] * in->y + proj[3][2] * in->z + proj[3][3];
    float inv_w = 1.0f / cw;

    float ndc_x = cx * inv_w;
    float ndc_y = cy * inv_w;
    float ndc_z = cz * inv_w;

    out->sx = vp_x0 + (ndc_x * 0.5f + 0.5f) * vp_w;
    out->sy = (0.5f - ndc_y * 0.5f) * 240.0f;
    out->sz = clampf((ndc_z * 0.5f + 0.5f) * 32766.0f, 0.0f, 32766.0f);
    out->r  = clampf(in->r * 255.0f, 0.0f, 255.0f);
    out->g  = clampf(in->g * 255.0f, 0.0f, 255.0f);
    out->b  = clampf(in->b * 255.0f, 0.0f, 255.0f);
}

static void rasterize_tri(
    uint8_t *fb, uint32_t stride, uint32_t format, uint32_t bpp,
    uint16_t *zbuf, int32_t vp_x0, int32_t vp_x1,
    const BifrostTriVertex *tv0, const BifrostTriVertex *tv1, const BifrostTriVertex *tv2,
    const float proj[4][4]
) {
    /* Early near-plane guard */
    float w0 = proj[3][0] * tv0->x + proj[3][1] * tv0->y + proj[3][2] * tv0->z + proj[3][3];
    float w1 = proj[3][0] * tv1->x + proj[3][1] * tv1->y + proj[3][2] * tv1->z + proj[3][3];
    float w2 = proj[3][0] * tv2->x + proj[3][1] * tv2->y + proj[3][2] * tv2->z + proj[3][3];
    if (w0 <= 0.05f || w1 <= 0.05f || w2 <= 0.05f) {
        return;
    }

    float f_vp_x0 = (float)vp_x0;
    float f_vp_w  = (float)(vp_x1 - vp_x0 + 1);
    ScreenVert v0, v1, v2;
    project_vertex(tv0, proj, f_vp_x0, f_vp_w, &v0);
    project_vertex(tv1, proj, f_vp_x0, f_vp_w, &v1);
    project_vertex(tv2, proj, f_vp_x0, f_vp_w, &v2);

    float area = (v1.sx - v0.sx) * (v2.sy - v0.sy) - (v1.sy - v0.sy) * (v2.sx - v0.sx);
    /* Back-face culling: DS CCW outward triangles have negative signed area in Y-down screen space */
    if (area >= -0.5f) {
        return;
    }
    ScreenVert tmp = v1;
    v1 = v2;
    v2 = tmp;

    int32_t x0 = (int32_t)v0.sx;
    int32_t y0 = (int32_t)v0.sy;
    int32_t x1 = (int32_t)v1.sx;
    int32_t y1 = (int32_t)v1.sy;
    int32_t x2 = (int32_t)v2.sx;
    int32_t y2 = (int32_t)v2.sy;

    int32_t min_x = x0;
    if (x1 < min_x) min_x = x1;
    if (x2 < min_x) min_x = x2;
    int32_t max_x = x0;
    if (x1 > max_x) max_x = x1;
    if (x2 > max_x) max_x = x2;

    int32_t min_y = y0;
    if (y1 < min_y) min_y = y1;
    if (y2 < min_y) min_y = y2;
    int32_t max_y = y0;
    if (y1 > max_y) max_y = y1;
    if (y2 > max_y) max_y = y2;

    if (min_x < vp_x0) min_x = vp_x0;
    if (max_x > vp_x1) max_x = vp_x1;
    if (min_y < 0) min_y = 0;
    if (max_y > 239) max_y = 239;
    if (min_x > max_x || min_y > max_y) {
        return;
    }

    /* Integer edge function matching positive area:
     * e(a, b, p) = (b.x - a.x)*(p.y - a.y) - (b.y - a.y)*(p.x - a.x)
     * e0 = e(v0, v1, p) -> weight of v2
     * e1 = e(v1, v2, p) -> weight of v0
     * e2 = e(v2, v0, p) -> weight of v1 */
    int32_t iarea = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
    if (iarea == 0) {
        return;
    }
    if (iarea < 0) {
        int32_t tx = x1; x1 = x2; x2 = tx;
        int32_t ty = y1; y1 = y2; y2 = ty;
        ScreenVert tv = v1; v1 = v2; v2 = tv;
        iarea = -iarea;
    }
    float inv_area = 1.0f / (float)iarea;

    int32_t e0_dx = -(y1 - y0);
    int32_t e0_dy =  (x1 - x0);
    int32_t e1_dx = -(y2 - y1);
    int32_t e1_dy =  (x2 - x1);
    int32_t e2_dx = -(y0 - y2);
    int32_t e2_dy =  (x0 - x2);

    /* Delta form from v0 eliminates float32 catastrophic cancellation
     * (since e1 + e2 + e0 == iarea and e1_d + e2_d + e0_d == 0):
     * - Z uses 12 fractional bits (max 32766 * 4096 = 134M << INT32_MAX)
     * - RGB uses 16 fractional bits (max 255 * 65536 = 16.7M << INT32_MAX) */
    float dz1 = v1.sz - v0.sz;
    float dz2 = v2.sz - v0.sz;
    float dr1 = v1.r  - v0.r;
    float dr2 = v2.r  - v0.r;
    float dg1 = v1.g  - v0.g;
    float dg2 = v2.g  - v0.g;
    float db1 = v1.b  - v0.b;
    float db2 = v2.b  - v0.b;

    float z_scale = 4096.0f * inv_area;
    float scale   = 65536.0f * inv_area;
    int32_t dz_dx = (int32_t)((e2_dx * dz1 + e0_dx * dz2) * z_scale);
    int32_t dz_dy = (int32_t)((e2_dy * dz1 + e0_dy * dz2) * z_scale);
    int32_t dr_dx = (int32_t)((e2_dx * dr1 + e0_dx * dr2) * scale);
    int32_t dr_dy = (int32_t)((e2_dy * dr1 + e0_dy * dr2) * scale);
    int32_t dg_dx = (int32_t)((e2_dx * dg1 + e0_dx * dg2) * scale);
    int32_t dg_dy = (int32_t)((e2_dy * dg1 + e0_dy * dg2) * scale);
    int32_t db_dx = (int32_t)((e2_dx * db1 + e0_dx * db2) * scale);
    int32_t db_dy = (int32_t)((e2_dy * db1 + e0_dy * db2) * scale);

    int32_t e0_col = (x1 - x0) * (min_y - y0) - (y1 - y0) * (min_x - x0);
    int32_t e1_col = (x2 - x1) * (min_y - y1) - (y2 - y1) * (min_x - x1);
    int32_t e2_col = (x0 - x2) * (min_y - y2) - (y0 - y2) * (min_x - x2);

    int32_t z_col = (int32_t)(v0.sz * 4096.0f  + (e2_col * dz1 + e0_col * dz2) * z_scale);
    int32_t r_col = (int32_t)(v0.r  * 65536.0f + (e2_col * dr1 + e0_col * dr2) * scale);
    int32_t g_col = (int32_t)(v0.g  * 65536.0f + (e2_col * dg1 + e0_col * dg2) * scale);
    int32_t b_col = (int32_t)(v0.b  * 65536.0f + (e2_col * db1 + e0_col * db2) * scale);

    const uint32_t is_bgr8 = (bpp == 3u) ? 1u : 0u;

    for (int32_t sx = min_x; sx <= max_x; sx++) {
        int32_t e0 = e0_col;
        int32_t e1 = e1_col;
        int32_t e2 = e2_col;
        int32_t z  = z_col;
        int32_t r  = r_col;
        int32_t g  = g_col;
        int32_t b  = b_col;

        uint8_t *col = fb + (uint32_t)sx * stride;
        uint16_t *zcol = zbuf + (uint32_t)sx * SCREEN_H;

        if (is_bgr8) {
            uint8_t *p = col + (239u - (uint32_t)min_y) * 3u;
            for (int32_t sy = min_y; sy <= max_y; sy++) {
                if ((e0 | e1 | e2) >= 0) {
                    int32_t zi = z >> 12;
                    if (zi < 0) zi = 0;
                    else if (zi > 32766) zi = 32766;
                    uint16_t z16 = (uint16_t)zi;
                    if (z16 < zcol[sy]) {
                        zcol[sy] = z16;
                        p[0] = clamp_u8_fp16(b);
                        p[1] = clamp_u8_fp16(g);
                        p[2] = clamp_u8_fp16(r);
                    }
                }
                e0 += e0_dy;
                e1 += e1_dy;
                e2 += e2_dy;
                z  += dz_dy;
                r  += dr_dy;
                g  += dg_dy;
                b  += db_dy;
                p  -= 3;
            }
        } else {
            for (int32_t sy = min_y; sy <= max_y; sy++) {
                if ((e0 | e1 | e2) >= 0) {
                    int32_t zi = z >> 12;
                    if (zi < 0) zi = 0;
                    else if (zi > 32766) zi = 32766;
                    uint16_t z16 = (uint16_t)zi;
                    if (z16 < zcol[sy]) {
                        zcol[sy] = z16;
                        write_px_raw(
                            col, 239u - (uint32_t)sy, format, bpp,
                            clamp_u8_fp16(r), clamp_u8_fp16(g), clamp_u8_fp16(b)
                        );
                    }
                }
                e0 += e0_dy;
                e1 += e1_dy;
                e2 += e2_dy;
                z  += dz_dy;
                r  += dr_dy;
                g  += dg_dy;
                b  += db_dy;
            }
        }

        e0_col += e0_dx;
        e1_col += e1_dx;
        e2_col += e2_dx;
        z_col  += dz_dx;
        r_col  += dr_dx;
        g_col  += dg_dx;
        b_col  += db_dx;
    }
}

static void render_stage4b_gxfifo(uint32_t left_fb, uint32_t stride, uint32_t format,
                                  uint16_t flags, uint32_t payload_len) {
    const uint32_t bpp = pdc_bpp(format);
    const uint32_t pillarbox = (flags & BIFROST_FLAG_PILLARBOX_4_3) ? 1u : 0u;
    const uint32_t vp_x0 = pillarbox ? 40u : 0u;
    const uint32_t vp_x1 = pillarbox ? 359u : 399u;

    BifrostGxState *gx = (BifrostGxState *)GX_STATE_VA;
    BifrostTriVertex *tris = (BifrostTriVertex *)TRI_BUF_VA;
    uint16_t *zbuf = (uint16_t *)ZBUF_VA;
    const uint32_t *words = (const uint32_t *)BFR1_PAYLOAD_SCRATCH_VA;

    bifrost_gx_init(gx);
    size_t nverts = bifrost_gx_execute(gx, words, payload_len >> 2u, tris, MAX_TRI_VERTS);
    TELEM->tri_count = (uint32_t)(nverts / 3u);

    float proj[4][4];
    BifrostAspectMode aspect = pillarbox
        ? BIFROST_ASPECT_PILLARBOX_320x240
        : BIFROST_ASPECT_WIDESCREEN_400x240;
    bifrost_gx_get_pica_projection(gx, aspect, proj);

    /* Fast word-aligned Z-buffer clear for active viewport columns only */
    uint32_t vp_w = vp_x1 - vp_x0 + 1u;
    memset(zbuf + vp_x0 * SCREEN_H, 0xFF, vp_w * SCREEN_H * sizeof(uint16_t));

    /* Clear framebuffer with 32-bit word fills + subtle 1px cyan viewport frame */
    const uint32_t px_black = pack_pixel_le(format, 0u,  0u,  0u);
    const uint32_t px_navy  = pack_pixel_le(format, 12u, 18u, 36u);
    const uint32_t px_cyan  = pack_pixel_le(format, 0u,  180u, 220u);

    uint8_t *fb = (uint8_t *)left_fb;
    for (uint32_t sx = 0u; sx < SCREEN_W; sx++) {
        uint8_t *col = fb + sx * stride;
        if (sx < vp_x0 || sx > vp_x1) {
            fill_col_solid(col, bpp, px_black, 0u, 0u, 0u);
        } else if (sx == vp_x0 || sx == vp_x1) {
            fill_col_solid(col, bpp, px_cyan, 0u, 180u, 220u);
        } else {
            fill_col_solid(col, bpp, px_navy, 12u, 18u, 36u);
            write_px_raw(col, 239u, format, bpp, 0u, 180u, 220u);
            write_px_raw(col, 0u,   format, bpp, 0u, 180u, 220u);
        }
    }

    for (size_t i = 0u; i + 2u < nverts; i += 3u) {
        rasterize_tri(
            fb, stride, format, bpp, zbuf,
            (int32_t)vp_x0, (int32_t)vp_x1,
            &tris[i + 0u], &tris[i + 1u], &tris[i + 2u],
            proj
        );
    }
}

__attribute__((section(".text.entry")))
void bifrost_swap_hook(
    uint32_t screen,
    uint32_t buf_idx,
    uint32_t left_fb,
    uint32_t right_fb,
    uint32_t stride,
    uint32_t format,
    uint32_t active_idx
) {
    if (screen == 0u &&
        left_fb >= 0x1F000000u && left_fb < 0x1F600000u &&
        stride >= 480u && stride <= 1024u) {
        BifrostStage4Telemetry *t = TELEM;
        t->swap_frames = t->swap_frames + 1u;
        t->top_fb_va   = left_fb;
        t->top_stride  = stride;
        t->top_format  = format;

        /* Read TwlBg's active completed Top-Screen LGYFB1 double-buffer VA */
        uint32_t lgy_va = *(volatile uint32_t *)LGYFB1_ACTIVE_VA_PTR;
        if (lgy_va < 0x1F300000u || lgy_va >= 0x1F600000u) {
            lgy_va = LGYFB1_FALLBACK_VA;
        }
        t->last_lgy_va = lgy_va;

        BifrostPacketHeader hdr;
        BifrostStatus st = bifrost_decode_morton_rgba8_frame(
            (const uint32_t *)lgy_va,
            &hdr,
            (void *)BFR1_DECODE_TEMP_VA,
            BFR1_PAYLOAD_MAX_BYTES
        );
        if (st != BIFROST_OK && lgy_va != LGYFB1_FALLBACK_VA) {
            st = bifrost_decode_morton_rgba8_frame(
                (const uint32_t *)LGYFB1_FALLBACK_VA,
                &hdr,
                (void *)BFR1_DECODE_TEMP_VA,
                BFR1_PAYLOAD_MAX_BYTES
            );
        }
        t->bfr1_status = (uint32_t)st;

        if (st == BIFROST_OK && hdr.pkt_type == BIFROST_PKT_GXFIFO && hdr.payload_len >= 4u) {
            memcpy((void *)BFR1_PAYLOAD_SCRATCH_VA, (const void *)BFR1_DECODE_TEMP_VA, hdr.payload_len);
            t->bfr1_frame_id    = hdr.frame_id;
            t->bfr1_flags_len   = ((uint32_t)hdr.flags << 16u) | (uint32_t)hdr.payload_len;
            t->bfr1_crc_ok_cnt  = t->bfr1_crc_ok_cnt + 1u;
            t->bfr1_hold        = BFR1_HOLD_FRAMES;
            t->last_frame_id    = hdr.frame_id;
            t->last_flags       = (uint32_t)hdr.flags;
            t->last_payload_len = (uint32_t)hdr.payload_len;
            render_stage4b_gxfifo(left_fb, stride, format, hdr.flags, hdr.payload_len);
        } else if (t->bfr1_hold > 0u && t->last_payload_len >= 4u) {
            t->bfr1_hold = t->bfr1_hold - 1u;
            render_stage4b_gxfifo(
                left_fb, stride, format, (uint16_t)t->last_flags, t->last_payload_len
            );
        }
    }

    ((twlbg_swap_fn_t)TWLBG_ORIG_SWAP_FN_THUMB)(
        screen, buf_idx, left_fb, right_fb, stride, format, active_idx
    );
}
