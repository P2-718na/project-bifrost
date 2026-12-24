/*
 * arm11_renderer/src/stage4_renderer.c
 *
 * Project Bifrost — Stage 4c Hardware DMP PICA200 Renderer inside TwlBg
 * Linked at live executable VMA 0x0012F000 (copied from .rodata 0x00394000
 * and flushed via svc 0x7A at boot before 0x00300000 is unmapped).
 *
 * Hooked at TwlBg_n3ds inner 0x00106090 (inside nngxSwapBuffers 0x00105F78),
 * right after glFlush + nngxWaitCmdlistDone and before PDC0/PDC1 buffer flip.
 *
 * Dedicated VRAM Bank A buffers (PA = VA - 0x07000000):
 *   0x1F200000 : PICA200 Color Renderbuffer (240x400 RGBA8 tiled, 384 KB)
 *   0x1F260000 : PICA200 Depth Renderbuffer (240x400 D24S8 tiled, 384 KB)
 *   0x1F2C0000 : PICA200 Vertex Buffer      (4096 x 28 B = 112 KB)
 *   0x1F2E0000 : PICA200 Command List       (16 KB)
 *
 * Zero writable .data/.bss sections: all mutable state lives in TwlBg's
 * boot-zeroed RW AXI WRAM region (0x00202040..0x0023BFFF), keeping
 * 0x00202000..0x0020203F reserved for the 0x00100620 RTCom + PEEK32 debugger.
 */

#include <stdint.h>
#include <stddef.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "vshader_pica.h"

#define TWLBG_ORIG_SWAP_FN_THUMB  0x001088C1u
#define TWLBG_FLUSH_DCACHE_THUMB  0x001093DDu
#define TWLBG_GX_MEMFILL_THUMB    0x0010C2FDu
#define TWLBG_GX_CMDLIST_THUMB    0x0010C339u
#define TWLBG_GX_DISPTRANS_THUMB  0x0010C391u

#define LGYFB1_ACTIVE_VA_PTR      0x0012A5FCu
#define LGYFB1_FALLBACK_VA        0x1F3A8180u
#define BFR1_PAYLOAD_SCRATCH_VA   0x00203000u
#define BFR1_DECODE_TEMP_VA       0x0023B000u
#define BFR1_PAYLOAD_MAX_BYTES    4096u
#define BFR1_HOLD_FRAMES          6u

#define GX_STATE_VA               0x00204000u
#define TRI_BUF_VA                0x00206000u
#define MAX_TRI_VERTS             1024u

#define PICA_COLOR_VA             0x1F200000u
#define PICA_DEPTH_VA             0x1F260000u
#define PICA_VBO_VA               0x1F2C0000u
#define PICA_CMD_VA               0x1F2E0000u
#define PICA_CMD_MAX_WORDS        4096u

#define VRAM_VA_TO_PA(va)         ((uint32_t)(va) - 0x07000000u)
#define PICA_COLOR_PA             VRAM_VA_TO_PA(PICA_COLOR_VA)
#define PICA_DEPTH_PA             VRAM_VA_TO_PA(PICA_DEPTH_VA)
#define PICA_VBO_PA               VRAM_VA_TO_PA(PICA_VBO_VA)

#define PICA_RB_SIZE              0x0005DC00u /* 240 * 400 * 4 = 384,000 B exact */
#define PICA_FB_W                 240u
#define PICA_FB_H                 400u

/* TwlBg_n3ds GX context (0x0012BF38 + 0x54) IRQ-cleared busy bitmask */
#define TWLBG_GX_BUSY_MASK        (*(volatile uint32_t *)0x0012BF8Cu)
#define GX_BUSY_PSC               (1u << 0u)
#define GX_BUSY_PPF               (1u << 4u)
#define GX_BUSY_P3D               (1u << 5u)
#define HW_WAIT_TIMEOUT           500000u

/* PICA200 GPU register indices */
#define GPUREG_FINALIZE                        0x0010u
#define GPUREG_FACECULLING_CONFIG              0x0040u
#define GPUREG_VIEWPORT_WIDTH                  0x0041u
#define GPUREG_VIEWPORT_INVW                   0x0042u
#define GPUREG_VIEWPORT_HEIGHT                 0x0043u
#define GPUREG_VIEWPORT_INVH                   0x0044u
#define GPUREG_DEPTHMAP_SCALE                  0x004Du
#define GPUREG_DEPTHMAP_OFFSET                 0x004Eu
#define GPUREG_SH_OUTMAP_TOTAL                 0x004Fu
#define GPUREG_SH_OUTMAP_O0                    0x0050u
#define GPUREG_SH_OUTMAP_O1                    0x0051u
#define GPUREG_SH_OUTATTR_MODE                 0x0064u
#define GPUREG_SCISSORTEST_MODE                0x0065u
#define GPUREG_SCISSORTEST_POS                 0x0066u
#define GPUREG_SCISSORTEST_DIM                 0x0067u
#define GPUREG_VIEWPORT_XY                     0x0068u
#define GPUREG_DEPTHMAP_ENABLE                 0x006Du
#define GPUREG_RENDERBUF_DIM                   0x006Eu
#define GPUREG_SH_OUTATTR_CLOCK                0x006Fu
#define GPUREG_LIGHTING_ENABLE0                0x008Fu
#define GPUREG_TEXENV0_SOURCE                  0x00C0u
#define GPUREG_TEXENV1_SOURCE                  0x00C8u
#define GPUREG_TEXENV2_SOURCE                  0x00D0u
#define GPUREG_TEXENV3_SOURCE                  0x00D8u
#define GPUREG_TEXENV_UPDATE_BUFFER            0x00E0u
#define GPUREG_TEXENV4_SOURCE                  0x00F0u
#define GPUREG_TEXENV5_SOURCE                  0x00F8u
#define GPUREG_TEXENV_BUFFER_COLOR             0x00FDu
#define GPUREG_COLOR_OPERATION                 0x0100u
#define GPUREG_LOGIC_OP                        0x0102u
#define GPUREG_FRAGOP_ALPHA_TEST               0x0104u
#define GPUREG_STENCIL_TEST                    0x0105u
#define GPUREG_DEPTH_COLOR_MASK                0x0107u
#define GPUREG_FRAMEBUFFER_INVALIDATE          0x0110u
#define GPUREG_FRAMEBUFFER_FLUSH               0x0111u
#define GPUREG_COLORBUFFER_READ                0x0112u
#define GPUREG_COLORBUFFER_WRITE               0x0113u
#define GPUREG_DEPTHBUFFER_READ                0x0114u
#define GPUREG_DEPTHBUFFER_WRITE               0x0115u
#define GPUREG_DEPTHBUFFER_FORMAT              0x0116u
#define GPUREG_COLORBUFFER_FORMAT              0x0117u
#define GPUREG_EARLYDEPTH_TEST2                0x0118u
#define GPUREG_FRAMEBUFFER_BLOCK32             0x011Bu
#define GPUREG_DEPTHBUFFER_LOC                 0x011Cu
#define GPUREG_COLORBUFFER_LOC                 0x011Du
#define GPUREG_FRAMEBUFFER_DIM                 0x011Eu
#define GPUREG_LIGHTING_ENABLE1                0x01C6u
#define GPUREG_ATTRIBBUFFERS_LOC               0x0200u
#define GPUREG_ATTRIBBUFFERS_FORMAT_LOW        0x0201u
#define GPUREG_ATTRIBBUFFERS_FORMAT_HIGH       0x0202u
#define GPUREG_ATTRIBBUFFER0_OFFSET            0x0203u
#define GPUREG_ATTRIBBUFFER0_CONFIG1           0x0204u
#define GPUREG_ATTRIBBUFFER0_CONFIG2           0x0205u
#define GPUREG_INDEXBUFFER_CONFIG              0x0227u
#define GPUREG_NUMVERTICES                     0x0228u
#define GPUREG_DRAWARRAYS                      0x022Eu
#define GPUREG_VSH_NUM_ATTR                    0x0242u
#define GPUREG_VSH_COM_MODE                    0x0244u
#define GPUREG_START_DRAW_FUNC0                0x0245u
#define GPUREG_VSH_OUTMAP_TOTAL1               0x024Au
#define GPUREG_VSH_OUTMAP_TOTAL2               0x0251u
#define GPUREG_PRIMITIVE_CONFIG                0x025Eu
#define GPUREG_RESTART_PRIMITIVE               0x025Fu
#define GPUREG_VSH_INPUTBUFFER_CONFIG          0x02B9u
#define GPUREG_VSH_ENTRYPOINT                  0x02BAu
#define GPUREG_VSH_ATTRIBUTES_PERMUTATION_LOW  0x02BBu
#define GPUREG_VSH_ATTRIBUTES_PERMUTATION_HIGH 0x02BCu
#define GPUREG_VSH_OUTMAP_MASK                 0x02BDu
#define GPUREG_VSH_CODETRANSFER_END            0x02BFu
#define GPUREG_VSH_FLOATUNIFORM_CONFIG         0x02C0u
#define GPUREG_VSH_FLOATUNIFORM_DATA           0x02C1u
#define GPUREG_VSH_CODETRANSFER_CONFIG         0x02CBu
#define GPUREG_VSH_CODETRANSFER_DATA           0x02CCu
#define GPUREG_VSH_OPDESCS_CONFIG              0x02D5u
#define GPUREG_VSH_OPDESCS_DATA                0x02D6u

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
    volatile uint32_t psc_spins;        /* 0x00202078 */
    volatile uint32_t p3d_spins;        /* 0x0020207C */
    volatile uint32_t ppf_spins;        /* 0x00202080 */
} BifrostStage4Telemetry;

#define TELEM ((BifrostStage4Telemetry *)0x00202040u)

typedef struct {
    float x, y, z;
    float r, g, b, a;
} PicaPosColorVert;

typedef void (*twlbg_swap_fn_t)(
    uint32_t screen, uint32_t buf_idx, uint32_t left_fb, uint32_t right_fb,
    uint32_t stride, uint32_t format, uint32_t active_idx
);
typedef void (*twlbg_flush_dcache_fn_t)(uint32_t addr, uint32_t size);
typedef void (*twlbg_gx_memfill_fn_t)(
    uint32_t buf0, uint32_t end0, uint32_t fill0, uint32_t ctrl0,
    uint32_t buf1, uint32_t end1, uint32_t fill1, uint32_t ctrl1
);
typedef void (*twlbg_gx_cmdlist_fn_t)(
    uint32_t cmd_va, uint32_t cmd_size, uint32_t flush_cache, uint32_t flags
);
typedef void (*twlbg_gx_disptrans_fn_t)(
    uint32_t src_va, uint32_t src_w, uint32_t src_h,
    uint32_t dst_va, uint32_t dst_w, uint32_t dst_h, uint32_t flags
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

static inline uint32_t f32_bits(float f) {
    union { float f; uint32_t u; } v;
    v.f = f;
    return v.u;
}

/* Matches libctru f32tof24 */
static uint32_t f32_to_f24(float f) {
    uint32_t u = f32_bits(f);
    uint32_t sign = (u >> 31u) << 23u;
    int32_t exp = (int32_t)((u << 1u) >> 24u) - 0x40;
    if (exp < 0) return sign;
    if (exp > 0x7F) return sign | 0x7F0000u;
    return sign | ((uint32_t)exp << 16u) | ((u << 9u) >> 16u);
}

/* Matches libctru f32tof31 */
static uint32_t f32_to_f31(float f) {
    uint32_t u = f32_bits(f);
    uint32_t sign = (u >> 31u) << 30u;
    int32_t exp = (int32_t)((u << 1u) >> 24u) - 0x40;
    if (exp < 0) return sign;
    if (exp > 0x7F) return sign | 0x3F800000u;
    return sign | ((uint32_t)exp << 23u) | (u & 0x007FFFFFu);
}

/* PICA200 command-list encoding: PARAM FIRST, HEADER SECOND, padded to even word count */
static inline void cmd_add_masked(uint32_t *buf, uint32_t *len, uint32_t reg,
                                  uint32_t mask, uint32_t val) {
    uint32_t i = *len;
    if (i + 2u > PICA_CMD_MAX_WORDS) return;
    buf[i + 0u] = val;
    buf[i + 1u] = ((mask & 0xFu) << 16u) | (reg & 0x3FFu);
    *len = i + 2u;
}

static inline void cmd_add_reg(uint32_t *buf, uint32_t *len, uint32_t reg, uint32_t val) {
    cmd_add_masked(buf, len, reg, 0xFu, val);
}

static void cmd_add_burst(uint32_t *buf, uint32_t *len, uint32_t reg,
                          uint32_t count, const uint32_t *vals, uint32_t incr) {
    if (count == 0u) return;
    uint32_t i = *len;
    uint32_t need = 1u + count + ((count & 1u) ? 0u : 1u);
    if (i + need > PICA_CMD_MAX_WORDS) return;
    buf[i + 0u] = vals[0];
    buf[i + 1u] = ((count - 1u) << 20u) | (0xFu << 16u) | (incr ? (1u << 31u) : 0u) | (reg & 0x3FFu);
    for (uint32_t k = 1u; k < count; k++) {
        buf[i + 1u + k] = vals[k];
    }
    if ((count & 1u) == 0u) {
        buf[i + 1u + count] = 0u; /* pad to 8-byte alignment */
    }
    *len = i + need;
}

static void cmd_add_texenv_passthrough(uint32_t *buf, uint32_t *len, uint32_t base_reg) {
    cmd_add_reg(buf, len, base_reg + 0u, 0x000F000Fu); /* SOURCE:   GPU_PREVIOUS */
    cmd_add_reg(buf, len, base_reg + 1u, 0x00000000u); /* OPERAND:  SRC_COLOR/SRC_ALPHA */
    cmd_add_reg(buf, len, base_reg + 2u, 0x00000000u); /* COMBINER: GPU_REPLACE */
    cmd_add_reg(buf, len, base_reg + 3u, 0x00000000u); /* COLOR */
    cmd_add_reg(buf, len, base_reg + 4u, 0x00000000u); /* SCALE:    1x */
}

/* Portrait 90-deg tilt + GPU_GEQUAL Z mapping ([-w, 0]), matching ctr_harness */
static void load_pica_tilted_projection(uint32_t out_u32[4][4], const float gl_rows[4][4]) {
    for (int col = 0; col < 4; col++) {
        float rx = gl_rows[0][col];
        float ry = gl_rows[1][col];
        float rz = gl_rows[2][col];
        float rw = gl_rows[3][col];
        /* PICA200 float uniform order is (w, z, y, x) */
        out_u32[0][3 - col] = f32_bits(-ry);
        out_u32[1][3 - col] = f32_bits(rx);
        out_u32[2][3 - col] = f32_bits(0.5f * rz - 0.5f * rw);
        out_u32[3][3 - col] = f32_bits(rw);
    }
}

static inline uint32_t wait_gx_bit_clear(uint32_t bit_mask) {
    uint32_t guard = HW_WAIT_TIMEOUT;
    while ((TWLBG_GX_BUSY_MASK & bit_mask) != 0u && --guard > 0u) {
    }
    return HW_WAIT_TIMEOUT - guard;
}

static void render_stage4c_pica200(uint32_t left_fb, uint32_t format,
                                   uint16_t flags, uint32_t payload_len) {
    const uint32_t pillarbox = (flags & BIFROST_FLAG_PILLARBOX_4_3) ? 1u : 0u;

    BifrostGxState *gx = (BifrostGxState *)GX_STATE_VA;
    BifrostTriVertex *tris = (BifrostTriVertex *)TRI_BUF_VA;
    PicaPosColorVert *vbo = (PicaPosColorVert *)PICA_VBO_VA;
    uint32_t *cmd = (uint32_t *)PICA_CMD_VA;
    const uint32_t *words = (const uint32_t *)BFR1_PAYLOAD_SCRATCH_VA;

    /* 1. Execute DS GXFIFO stream into view-space triangles */
    bifrost_gx_init(gx);
    size_t nverts = bifrost_gx_execute(gx, words, payload_len >> 2u, tris, MAX_TRI_VERTS);
    TELEM->tri_count = (uint32_t)(nverts / 3u);

    for (size_t i = 0u; i < nverts; i++) {
        vbo[i].x = tris[i].x;
        vbo[i].y = tris[i].y;
        vbo[i].z = tris[i].z;
        vbo[i].r = tris[i].r;
        vbo[i].g = tris[i].g;
        vbo[i].b = tris[i].b;
        vbo[i].a = tris[i].a;
    }
    if (nverts > 0u) {
        ((twlbg_flush_dcache_fn_t)TWLBG_FLUSH_DCACHE_THUMB)(
            PICA_VBO_VA, (uint32_t)(nverts * sizeof(PicaPosColorVert))
        );
    }

    /* 2. Hardware clear Color (navy in 15:9, black in 4:3 pillarbox) + Depth=0 (GEQUAL) */
    uint32_t clear_rgba = pillarbox ? 0x000000FFu : 0x0C1224FFu;
    ((twlbg_gx_memfill_fn_t)TWLBG_GX_MEMFILL_THUMB)(
        PICA_COLOR_VA, PICA_COLOR_VA + 0x5DC00u, clear_rgba, 0x0201u,
        PICA_DEPTH_VA, PICA_DEPTH_VA + 0x5DC00u, 0x00000000u, 0x0201u
    );
    uint32_t psc_spins = wait_gx_bit_clear(GX_BUSY_PSC);
    if (pillarbox) {
        /* Fill tile-row-aligned 320x240 inner viewport (y = 40..359) with navy */
        ((twlbg_gx_memfill_fn_t)TWLBG_GX_MEMFILL_THUMB)(
            PICA_COLOR_VA + 0x9600u, PICA_COLOR_VA + 0x54600u, 0x0C1224FFu, 0x0201u,
            0u, 0u, 0u, 0u
        );
        psc_spins += wait_gx_bit_clear(GX_BUSY_PSC);
    }
    TELEM->psc_spins = psc_spins;

    /* 3. Build PICA200 command list */
    float gl_proj[4][4];
    uint32_t pica_proj[4][4];
    BifrostAspectMode aspect = pillarbox
        ? BIFROST_ASPECT_PILLARBOX_320x240
        : BIFROST_ASPECT_WIDESCREEN_400x240;
    bifrost_gx_get_pica_projection(gx, aspect, gl_proj);
    load_pica_tilted_projection(pica_proj, gl_proj);

    const uint32_t vp_x = 0u;
    const uint32_t vp_y = pillarbox ? 40u : 0u;
    const uint32_t vp_w = PICA_FB_W;
    const uint32_t vp_h = pillarbox ? 320u : PICA_FB_H;

    uint32_t clen = 0u;

    /* Invalidate FB, disable TwlBg texture unit 0 / earlydepth / fragop clip */
    cmd_add_reg(cmd, &clen, GPUREG_FRAMEBUFFER_INVALIDATE, 1u);
    cmd_add_reg(cmd, &clen, 0x0080u, 0x00011000u); /* TEXUNIT_CONFIG: clear cache, disable all units */
    cmd_add_reg(cmd, &clen, 0x0062u, 0u);          /* EARLYDEPTH_TEST1: off */
    cmd_add_reg(cmd, &clen, 0x0047u, 0u);          /* FRAGOP_CLIP: off */

    /* Renderbuffer setup (240x400 RGBA8 + D24S8) */
    cmd_add_reg(cmd, &clen, GPUREG_COLORBUFFER_LOC,    PICA_COLOR_PA >> 3u);
    cmd_add_reg(cmd, &clen, GPUREG_DEPTHBUFFER_LOC,    PICA_DEPTH_PA >> 3u);
    cmd_add_reg(cmd, &clen, GPUREG_COLORBUFFER_FORMAT, 0x00000002u); /* RGBA8 */
    cmd_add_reg(cmd, &clen, GPUREG_DEPTHBUFFER_FORMAT, 0x00000003u); /* D24S8 */
    cmd_add_reg(cmd, &clen, GPUREG_COLORBUFFER_READ,   0xFu);
    cmd_add_reg(cmd, &clen, GPUREG_COLORBUFFER_WRITE,  0xFu);
    cmd_add_reg(cmd, &clen, GPUREG_DEPTHBUFFER_READ,   0x3u);
    cmd_add_reg(cmd, &clen, GPUREG_DEPTHBUFFER_WRITE,  0x3u);
    cmd_add_reg(cmd, &clen, GPUREG_FRAMEBUFFER_BLOCK32, 0u);
    cmd_add_reg(cmd, &clen, GPUREG_EARLYDEPTH_TEST2,   0u);
    cmd_add_reg(cmd, &clen, GPUREG_RENDERBUF_DIM,      (1u << 24u) | ((PICA_FB_H - 1u) << 12u) | PICA_FB_W);
    cmd_add_reg(cmd, &clen, GPUREG_FRAMEBUFFER_DIM,    (1u << 24u) | ((PICA_FB_H - 1u) << 12u) | PICA_FB_W);

    /* Viewport, scissor, depthmap, culling & fragops */
    cmd_add_reg(cmd, &clen, GPUREG_VIEWPORT_XY,        (vp_y << 16u) | vp_x);
    cmd_add_reg(cmd, &clen, GPUREG_VIEWPORT_WIDTH,     f32_to_f24((float)vp_w * 0.5f));
    cmd_add_reg(cmd, &clen, GPUREG_VIEWPORT_INVW,      f32_to_f31(2.0f / (float)vp_w) << 1u);
    cmd_add_reg(cmd, &clen, GPUREG_VIEWPORT_HEIGHT,    f32_to_f24((float)vp_h * 0.5f));
    cmd_add_reg(cmd, &clen, GPUREG_VIEWPORT_INVH,      f32_to_f31(2.0f / (float)vp_h) << 1u);
    cmd_add_reg(cmd, &clen, GPUREG_SCISSORTEST_MODE,   3u);
    cmd_add_reg(cmd, &clen, GPUREG_SCISSORTEST_POS,    (vp_y << 16u) | vp_x);
    cmd_add_reg(cmd, &clen, GPUREG_SCISSORTEST_DIM,    ((vp_y + vp_h - 1u) << 16u) | (vp_x + vp_w - 1u));
    cmd_add_reg(cmd, &clen, GPUREG_DEPTHMAP_ENABLE,    1u);
    cmd_add_reg(cmd, &clen, GPUREG_DEPTHMAP_SCALE,     f32_to_f24(-1.0f));
    cmd_add_reg(cmd, &clen, GPUREG_DEPTHMAP_OFFSET,    f32_to_f24(0.0f));
    cmd_add_reg(cmd, &clen, GPUREG_FACECULLING_CONFIG, 0u); /* GPU_CULL_NONE */
    cmd_add_reg(cmd, &clen, GPUREG_COLOR_OPERATION,    0x00E40000u);
    cmd_add_reg(cmd, &clen, GPUREG_LOGIC_OP,           3u); /* GPU_LOGICOP_COPY */
    cmd_add_reg(cmd, &clen, GPUREG_FRAGOP_ALPHA_TEST,  0u);
    cmd_add_reg(cmd, &clen, GPUREG_STENCIL_TEST,       0u);
    cmd_add_reg(cmd, &clen, GPUREG_DEPTH_COLOR_MASK,   0x00001F71u); /* DepthTest=1, GEQUAL(7), RGBA=0xF, DepthWrite=1 */

    /* Lighting disabled; TexEnv0 = PRIMARY_COLOR REPLACE, TexEnv1..5 = PREVIOUS REPLACE */
    cmd_add_reg(cmd, &clen, GPUREG_LIGHTING_ENABLE0, 0u);
    cmd_add_reg(cmd, &clen, GPUREG_LIGHTING_ENABLE1, 0u);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 0u, 0x00000000u); /* PRIMARY_COLOR */
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 1u, 0x00000000u);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 2u, 0x00000000u); /* GPU_REPLACE */
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 3u, 0xFFFFFFFFu);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 4u, 0x00000000u);
    cmd_add_texenv_passthrough(cmd, &clen, GPUREG_TEXENV1_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, GPUREG_TEXENV2_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, GPUREG_TEXENV3_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, GPUREG_TEXENV4_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, GPUREG_TEXENV5_SOURCE);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV_UPDATE_BUFFER, 0u);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV_BUFFER_COLOR,  0u);

    /* Upload vertex shader code, operand descriptors, constants, and output maps */
    cmd_add_reg(cmd, &clen, GPUREG_VSH_CODETRANSFER_CONFIG, 0u);
    cmd_add_burst(cmd, &clen, GPUREG_VSH_CODETRANSFER_DATA, VSH_CODE_WORDS, VSH_CODE, 0u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_CODETRANSFER_END, 1u);

    cmd_add_reg(cmd, &clen, GPUREG_VSH_OPDESCS_CONFIG, 0u);
    cmd_add_burst(cmd, &clen, GPUREG_VSH_OPDESCS_DATA, VSH_OPDESCS_WORDS, VSH_OPDESCS, 0u);

    cmd_add_reg(cmd, &clen, GPUREG_VSH_ENTRYPOINT, 0x7FFF0000u | VSH_MAIN_OFFSET);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_COM_MODE,   0u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_NUM_ATTR,   1u); /* 2 inputs: v0=pos, v1=color */
    cmd_add_masked(cmd, &clen, 0x0229u, 0xAu, 0x00000000u); /* GEOSTAGE_CONFIG: off */
    cmd_add_reg(cmd, &clen, 0x0252u, 0u);                   /* GSH_MISC0 */
    cmd_add_reg(cmd, &clen, 0x0254u, 0u);                   /* GSH_MISC1 */
    cmd_add_reg(cmd, &clen, 0x0289u, 0x08000100u);          /* GSH_INPUTBUFFER_CONFIG: disable GSH */
    cmd_add_masked(cmd, &clen, GPUREG_VSH_INPUTBUFFER_CONFIG, 0xBu, 0xA0000001u);
    cmd_add_reg(cmd, &clen, 0x02B0u, 0x7FFF0000u);          /* VSH_BOOLUNIFORM */
    cmd_add_reg(cmd, &clen, GPUREG_VSH_ATTRIBUTES_PERMUTATION_LOW,  0x00000010u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_ATTRIBUTES_PERMUTATION_HIGH, 0x00000000u);

    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTMAP_TOTAL,  2u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_OUTMAP_TOTAL1, 1u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_OUTMAP_TOTAL2, 1u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_OUTMAP_MASK,  0x00000003u);
    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTMAP_O0,     0x03020100u); /* pos: x,y,z,w */
    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTMAP_O1,     0x0B0A0908u); /* clr: r,g,b,a */
    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTATTR_MODE,  0u);
    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTATTR_CLOCK, 0x00000003u);

    for (uint32_t i = 0u; i < VSH_CONST_COUNT; i++) {
        cmd_add_reg(cmd, &clen, GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | VSH_CONSTS[i].reg);
        cmd_add_burst(cmd, &clen, GPUREG_VSH_FLOATUNIFORM_DATA, 4u, VSH_CONSTS[i].d, 0u);
    }

    cmd_add_reg(cmd, &clen, GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | VSH_UNIF_PROJ_REG);
    cmd_add_burst(cmd, &clen, GPUREG_VSH_FLOATUNIFORM_DATA, 16u, &pica_proj[0][0], 0u);

    /* Vertex buffer & draw call (matching libcitro3d C3Di_BufInfoBind + C3D_DrawArrays) */
    if (nverts >= 3u) {
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFERS_LOC,         PICA_VBO_PA >> 3u);
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFERS_FORMAT_LOW,  0x000000FBu); /* v0=3f, v1=4f */
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFERS_FORMAT_HIGH, 0x10000000u); /* 2 attributes */
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFER0_OFFSET,      0u);
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFER0_CONFIG1,     0x00000010u);
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFER0_CONFIG2,     (2u << 28u) | (28u << 16u));

        /* Clear stale TwlBg attribute buffers 1..11 (0x0206..0x0226) */
        for (uint32_t r = 0x0206u; r <= 0x0226u; r++) {
            cmd_add_reg(cmd, &clen, r, 0u);
        }

        cmd_add_masked(cmd, &clen, GPUREG_PRIMITIVE_CONFIG, 0x1u, 1u); /* num_out - 1 = 1 */
        cmd_add_masked(cmd, &clen, GPUREG_PRIMITIVE_CONFIG, 0x2u, 0u); /* GPU_TRIANGLES = 0 */
        cmd_add_reg(cmd, &clen, GPUREG_RESTART_PRIMITIVE,   1u);
        cmd_add_reg(cmd, &clen, GPUREG_INDEXBUFFER_CONFIG,  0x80000000u);
        cmd_add_reg(cmd, &clen, GPUREG_NUMVERTICES,         (uint32_t)nverts);
        cmd_add_reg(cmd, &clen, 0x022Au,                    0u);       /* VERTEX_OFFSET = 0 */
        cmd_add_masked(cmd, &clen, 0x0253u,                 0x1u, 1u); /* GEOSTAGE_CONFIG2 = 1 */
        cmd_add_masked(cmd, &clen, GPUREG_START_DRAW_FUNC0, 0x1u, 0u);
        cmd_add_reg(cmd, &clen, GPUREG_DRAWARRAYS,          1u);
        cmd_add_masked(cmd, &clen, GPUREG_START_DRAW_FUNC0, 0x1u, 1u);
        cmd_add_masked(cmd, &clen, 0x0253u,                 0x1u, 0u);
        cmd_add_reg(cmd, &clen, 0x0231u,                    1u);       /* VTX_FUNC = 1 */
    }

    cmd_add_reg(cmd, &clen, GPUREG_FRAMEBUFFER_FLUSH,      1u);
    cmd_add_reg(cmd, &clen, GPUREG_FRAMEBUFFER_INVALIDATE, 1u);
    cmd_add_reg(cmd, &clen, GPUREG_FINALIZE,               0x12345678u);

    /* Pad command list size to 16-byte multiple (4 words) */
    while ((clen & 3u) != 0u && clen < PICA_CMD_MAX_WORDS) {
        cmd[clen++] = 0u;
    }

    ((twlbg_gx_cmdlist_fn_t)TWLBG_GX_CMDLIST_THUMB)(
        PICA_CMD_VA, clen * sizeof(uint32_t), 1u, 0u
    );
    TELEM->p3d_spins = wait_gx_bit_clear(GX_BUSY_P3D);

    /* 4. Hardware DisplayTransfer from tiled RGBA8 renderbuffer -> linear Top LCD back buffer */
    uint32_t dt_flags = ((format & 7u) << 12u); /* IN=RGBA8(0), OUT=format, untiled, no flip */
    ((twlbg_gx_disptrans_fn_t)TWLBG_GX_DISPTRANS_THUMB)(
        PICA_COLOR_VA, PICA_FB_W, PICA_FB_H,
        left_fb, PICA_FB_W, PICA_FB_H,
        dt_flags
    );
    TELEM->ppf_spins = wait_gx_bit_clear(GX_BUSY_PPF);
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
            render_stage4c_pica200(left_fb, format, hdr.flags, hdr.payload_len);
        } else if (t->bfr1_hold > 0u && t->last_payload_len >= 4u) {
            t->bfr1_hold = t->bfr1_hold - 1u;
            render_stage4c_pica200(
                left_fb, format, (uint16_t)t->last_flags, t->last_payload_len
            );
        }
    }

    ((twlbg_swap_fn_t)TWLBG_ORIG_SWAP_FN_THUMB)(
        screen, buf_idx, left_fb, right_fb, stride, format, active_idx
    );
}
