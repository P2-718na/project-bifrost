/*
 * arm11_renderer/src/stage4_renderer.c
 *
 * Project Bifrost — Phase 3 + Phase 4b Hardware DMP PICA200 Renderer inside TwlBg_n3ds
 * Linked at live executable VMA 0x0012F000 (copied from .rodata 0x00394000
 * and flushed via svc 0x7A at boot before 0x00300000 is unmapped).
 *
 * Hooked at TwlBg_n3ds inner 0x00106090 (inside nngxSwapBuffers 0x00105F78),
 * right after glFlush + nngxWaitCmdlistDone and before PDC0/PDC1 buffer flip.
 *
 * Verified New 3DS Memory Layout (zero .data/.bss, zero TwlBg collisions):
 *   AXI WRAM (0x00202000..0x0022FFFF):
 *     0x00202000 : RTCom + PEEK32 debugger (64 B, reserved)
 *     0x00202040 : BifrostStage4Telemetry (0x00202040..0x00202094)
 *     0x00202100 : BifrostPicaTexCache (128 slots, ~4 KB)
 *     0x00204000 : BifrostGxState (4,112 B)
 *     0x00206000 : BifrostDrawBatch batches[450] (~37 KB)
 *     0x0020F400 : uint8_t batch_tex_slot[450] (450 B)
 *     0x00210000 : BFR1_DECODE_TEMP_VA (64 KB)
 *     0x00220000 : BFR1_PAYLOAD_SCRATCH_VA (64 KB)
 *   VRAM Bank A Upper (0x1F120000..0x1F2FDC00, PA = VA - 0x07000000):
 *     0x1F120000 : PICA200 16-bit Morton Texture Pool (512 KB)
 *     0x1F1A0000 : PICA200 Command List (64 KB = 16,384 words)
 *     0x1F1B0000 : PICA200 Vertex Buffer (576 KB = 16,384 x 36 B BifrostTriVertex)
 *     0x1F240000 : PICA200 Color Renderbuffer (240x400 RGBA8 tiled, 384 KB)
 *     0x1F2A0000 : PICA200 Depth Renderbuffer (240x400 D24S8 tiled, 384 KB;
 *                  also reused as 256 KB RGBA8 decode scratch BEFORE clear!)
 *   VRAM Bank B Free Top (0x1F500000..0x1F5FAFFF, above TwlBg 0x1F300000..0x1F4FD800):
 *     0x1F500000 : BifrostTexMemory (~608 KB: 512 KB tex + 96 KB pltt)
 *     0x1F599000 : BifrostDlCache   (~389 KB: 384 KB pool + 256 slots)
 */

#include <stdint.h>
#include <stddef.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "bifrost_texture.h"
#include "bifrost_dl_cache.h"
#include "vshader_pica.h"

#define TWLBG_ORIG_SWAP_FN_THUMB  0x001088C1u
#define TWLBG_FLUSH_DCACHE_THUMB  0x001093DDu
#define TWLBG_GX_MEMFILL_THUMB    0x0010C2FDu
#define TWLBG_GX_CMDLIST_THUMB    0x0010C339u
#define TWLBG_GX_DISPTRANS_THUMB  0x0010C391u

#define LGYFB1_ACTIVE_VA_PTR      0x0012A5FCu
#define LGYFB1_FALLBACK_VA        0x1F3A8180u
#define BFR1_PAYLOAD_MAX_BYTES    65535u
#define BFR1_HOLD_FRAMES          6u

/* Cached AXI WRAM allocations */
#define PICA_TEX_CACHE_VA         0x00202100u
#define GX_STATE_VA               0x00204000u
#define BATCH_BUF_VA              0x00206000u
#define BATCH_TEX_SLOT_VA         0x0020F400u
#define BFR1_DECODE_TEMP_VA       0x00210000u
#define BFR1_PAYLOAD_SCRATCH_VA   0x00220000u

#define MAX_BATCHES               450u
#define MAX_TRI_VERTS             16384u

/* VRAM Bank A allocations (PA = VA - 0x07000000) */
#define PICA_TEX_POOL_VA          0x1F120000u
#define PICA_TEX_POOL_SIZE        0x00080000u /* 512 KB */
#define PICA_CMD_VA               0x1F1A0000u
#define PICA_CMD_MAX_WORDS        16384u      /* 64 KB */
#define PICA_VBO_VA               0x1F1B0000u /* 576 KB (16,384 x 36 B) */
#define PICA_COLOR_VA             0x1F240000u
#define PICA_DEPTH_VA             0x1F2A0000u
#define PICA_TEX_SCRATCH_MAX      (256u * 256u * 4u) /* 256 KB inside PICA_DEPTH_VA */

/* VRAM Bank B free top allocations */
#define TEX_MEM_VA                0x1F500000u
#define DL_CACHE_VA               0x1F599000u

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
#define GPUREG_SH_OUTMAP_O2                    0x0052u
#define GPUREG_SH_OUTATTR_MODE                 0x0064u
#define GPUREG_SCISSORTEST_MODE                0x0065u
#define GPUREG_SCISSORTEST_POS                 0x0066u
#define GPUREG_SCISSORTEST_DIM                 0x0067u
#define GPUREG_VIEWPORT_XY                     0x0068u
#define GPUREG_DEPTHMAP_ENABLE                 0x006Du
#define GPUREG_RENDERBUF_DIM                   0x006Eu
#define GPUREG_SH_OUTATTR_CLOCK                0x006Fu
#define GPUREG_TEXUNIT_CONFIG                  0x0080u
#define GPUREG_TEXUNIT0_BORDER_COLOR           0x0081u
#define GPUREG_TEXUNIT0_DIM                    0x0082u
#define GPUREG_TEXUNIT0_PARAM                  0x0083u
#define GPUREG_TEXUNIT0_LOD                    0x0084u
#define GPUREG_TEXUNIT0_ADDR1                  0x0085u
#define GPUREG_TEXUNIT0_TYPE                   0x008Eu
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
#define GPUREG_BLEND_FUNC                      0x0101u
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

/* Preserve exact offsets 0x00202040..0x00202080 for NDS telemetry HUD */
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
    volatile uint32_t initialized;      /* 0x00202084 */
    volatile uint32_t batch_count;      /* 0x00202088 */
    volatile uint32_t tex_cache_cnt;    /* 0x0020208C */
    volatile uint32_t dl_active_cnt;    /* 0x00202090 */
    volatile uint32_t last_pkt_type;    /* 0x00202094 */
} BifrostStage4Telemetry;

#define TELEM ((BifrostStage4Telemetry *)0x00202040u)

#define PICA_TEX_CACHE_SLOTS 128u

typedef struct {
    uint32_t teximage_param;
    uint32_t pltt_base;
    uint32_t tex_gen;
    uint32_t pltt_gen;
    uint32_t vram_va;
    uint32_t dim_reg;   /* (width << 16) | height */
    uint32_t param_reg; /* wrap S/T + GPU_NEAREST */
    uint16_t pica_fmt;  /* 2=RGBA5551, 4=RGBA4 */
    uint8_t  used;
    uint8_t  pad;
} BifrostPicaTexSlot; /* 32 bytes exact */

typedef struct {
    BifrostPicaTexSlot slots[PICA_TEX_CACHE_SLOTS]; /* 4,096 B */
    uint32_t pool_used;
    uint32_t active_count;
    uint32_t next_evict;
    uint32_t frame_tick;
} BifrostPicaTexCache;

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

/* Freestanding memory helpers (-nostdlib) */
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

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d == s || n == 0u) {
        return dst;
    }
    if (d < s) {
        return memcpy(dst, src, n);
    }
    d += n;
    s += n;
    while (n-- > 0u) {
        *--d = *--s;
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    while (n-- > 0u) {
        if (*pa != *pb) {
            return (int)*pa - (int)*pb;
        }
        pa++;
        pb++;
    }
    return 0;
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

static inline uint32_t pica_wrap_mode(bool repeat, bool flip) {
    if (!repeat) return 0u;      /* GPU_CLAMP_TO_EDGE */
    return flip ? 3u : 2u;       /* GPU_MIRRORED_REPEAT : GPU_REPEAT */
}

/* Returns slot index 0..127 on success, or 0xFFu if untextured/unsupported.
 * Uses PICA_DEPTH_VA as temporary 256 KB RGBA8 decode scratch (MUST run before GX_MemoryFill!). */
static uint8_t lookup_or_upload_pica_tex(
    BifrostPicaTexCache *tc,
    const BifrostTexMemory *tex_mem,
    uint32_t teximage_param,
    uint32_t pltt_base
) {
    BifrostTexInfo info;
    bifrost_tex_parse_param(teximage_param, &info);
    if (info.format == BIFROST_TEX_FMT_NONE) {
        return 0xFFu;
    }

    /* 1. Exact cache hit */
    for (uint32_t i = 0u; i < PICA_TEX_CACHE_SLOTS; i++) {
        const BifrostPicaTexSlot *s = &tc->slots[i];
        if (s->used &&
            s->teximage_param == teximage_param &&
            s->pltt_base      == pltt_base &&
            s->tex_gen        == tex_mem->tex_gen &&
            s->pltt_gen       == tex_mem->pltt_gen) {
            return (uint8_t)i;
        }
    }

    uint32_t pixels = (uint32_t)info.width * (uint32_t)info.height;
    if (pixels == 0u || pixels > (PICA_TEX_SCRATCH_MAX / 4u) ||
        info.width < 8u || info.height < 8u) {
        return 0xFFu;
    }

    /* 2. Decode DS texture into temporary RGBA8 scratch (reusing PICA_DEPTH_VA pre-clear) */
    if (!bifrost_tex_decode_rgba8(
            tex_mem, teximage_param, pltt_base,
            (uint8_t *)PICA_DEPTH_VA, PICA_TEX_SCRATCH_MAX)) {
        return 0xFFu;
    }

    /* 3. Allocate from contiguous 512 KB PICA texture pool (simple reset on full) */
    uint32_t tex_bytes = (pixels * 2u + 15u) & ~15u;
    if (tex_bytes > PICA_TEX_POOL_SIZE) {
        return 0xFFu;
    }
    if (tc->pool_used + tex_bytes > PICA_TEX_POOL_SIZE) {
        memset(tc->slots, 0, sizeof(tc->slots));
        tc->pool_used = 0u;
        tc->active_count = 0u;
        tc->next_evict = 0u;
    }

    uint32_t slot_idx = PICA_TEX_CACHE_SLOTS;
    for (uint32_t i = 0u; i < PICA_TEX_CACHE_SLOTS; i++) {
        if (!tc->slots[i].used) {
            slot_idx = i;
            break;
        }
    }
    if (slot_idx >= PICA_TEX_CACHE_SLOTS) {
        memset(tc->slots, 0, sizeof(tc->slots));
        tc->pool_used = 0u;
        tc->active_count = 0u;
        slot_idx = 0u;
    }

    uint32_t tex_va = PICA_TEX_POOL_VA + tc->pool_used;
    bool use_rgba4 = (info.format == BIFROST_TEX_FMT_A3I5 || info.format == BIFROST_TEX_FMT_A5I3);
    if (!bifrost_tex_swizzle_pica16(
            (const uint8_t *)PICA_DEPTH_VA,
            info.width, info.height,
            use_rgba4,
            (uint16_t *)tex_va)) {
        return 0xFFu;
    }

    ((twlbg_flush_dcache_fn_t)TWLBG_FLUSH_DCACHE_THUMB)(tex_va, tex_bytes);
    tc->pool_used += tex_bytes;

    BifrostPicaTexSlot *dst = &tc->slots[slot_idx];
    dst->teximage_param = teximage_param;
    dst->pltt_base      = pltt_base;
    dst->tex_gen        = tex_mem->tex_gen;
    dst->pltt_gen       = tex_mem->pltt_gen;
    dst->vram_va        = tex_va;
    dst->dim_reg        = ((uint32_t)info.width << 16u) | (uint32_t)info.height;
    dst->param_reg      = (pica_wrap_mode(info.repeat_s, info.flip_s) << 12u) |
                          (pica_wrap_mode(info.repeat_t, info.flip_t) << 8u);
    dst->pica_fmt       = use_rgba4 ? 4u : 2u; /* GPU_RGBA4 : GPU_RGBA5551 */
    dst->used           = 1u;
    tc->active_count++;

    return (uint8_t)slot_idx;
}

static void render_stage4c_pica200(uint32_t left_fb, uint32_t format,
                                   uint16_t flags, uint32_t payload_len) {
    const uint32_t pillarbox = (flags & BIFROST_FLAG_PILLARBOX_4_3) ? 1u : 0u;

    BifrostGxState      *gx       = (BifrostGxState *)GX_STATE_VA;
    BifrostTriVertex    *vbo      = (BifrostTriVertex *)PICA_VBO_VA;
    BifrostDrawBatch    *batches  = (BifrostDrawBatch *)BATCH_BUF_VA;
    uint8_t             *tex_slot = (uint8_t *)BATCH_TEX_SLOT_VA;
    BifrostTexMemory    *tex_mem  = (BifrostTexMemory *)TEX_MEM_VA;
    BifrostDlCache      *dl_cache = (BifrostDlCache *)DL_CACHE_VA;
    BifrostPicaTexCache *tc       = (BifrostPicaTexCache *)PICA_TEX_CACHE_VA;
    uint32_t            *cmd      = (uint32_t *)PICA_CMD_VA;
    const uint32_t      *words    = (const uint32_t *)BFR1_PAYLOAD_SCRATCH_VA;

    /* 1. Execute DS GXFIFO stream (+ cached CALL_DL) directly into PICA_VBO_VA */
    size_t nbatches = 0u;
    bifrost_gx_reset_frame(gx);
    size_t nverts = bifrost_gx_execute_batched_cached(
        gx, words, payload_len >> 2u, dl_cache,
        vbo, MAX_TRI_VERTS, batches, MAX_BATCHES, &nbatches
    );
    TELEM->tri_count     = (uint32_t)(nverts / 3u);
    TELEM->batch_count   = (uint32_t)nbatches;
    TELEM->dl_active_cnt = dl_cache->active_count;

    if (nverts > 0u) {
        ((twlbg_flush_dcache_fn_t)TWLBG_FLUSH_DCACHE_THUMB)(
            PICA_VBO_VA, (uint32_t)(nverts * sizeof(BifrostTriVertex))
        );
    }

    /* 2. Pre-clear texture upload pass (uses PICA_DEPTH_VA as RGBA8 scratch BEFORE clear!) */
    tc->frame_tick++;
    for (size_t b = 0u; b < nbatches; b++) {
        uint32_t attr = batches[b].polygon_attr;
        uint32_t alpha5 = (attr >> GX_POLYATTR_ALPHA_SHIFT) & 0x1Fu;
        uint32_t fmt = (batches[b].teximage_param >> 26u) & 7u;
        if (fmt != BIFROST_TEX_FMT_NONE && alpha5 != 0u && batches[b].vert_count >= 3u) {
            tex_slot[b] = lookup_or_upload_pica_tex(
                tc, tex_mem, batches[b].teximage_param, batches[b].pltt_base
            );
        } else {
            tex_slot[b] = 0xFFu;
        }
    }
    TELEM->tex_cache_cnt = tc->active_count;

    /* 3. Hardware clear Color (navy in 15:9, black in 4:3 pillarbox) + Depth=0 (GEQUAL) */
    uint32_t clear_rgba = pillarbox ? 0x000000FFu : 0x0C1224FFu;
    ((twlbg_gx_memfill_fn_t)TWLBG_GX_MEMFILL_THUMB)(
        PICA_COLOR_VA, PICA_COLOR_VA + PICA_RB_SIZE, clear_rgba, 0x0201u,
        PICA_DEPTH_VA, PICA_DEPTH_VA + PICA_RB_SIZE, 0x00000000u, 0x0201u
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

    /* 4. Build PICA200 command list */
    BifrostAspectMode aspect = pillarbox
        ? BIFROST_ASPECT_PILLARBOX_320x240
        : BIFROST_ASPECT_WIDESCREEN_400x240;

    const uint32_t vp_x = 0u;
    const uint32_t vp_y = pillarbox ? 40u : 0u;
    const uint32_t vp_w = PICA_FB_W;
    const uint32_t vp_h = pillarbox ? 320u : PICA_FB_H;

    uint32_t clen = 0u;

    /* Invalidate FB, disable TwlBg texture unit 0 / earlydepth / fragop clip */
    cmd_add_reg(cmd, &clen, GPUREG_FRAMEBUFFER_INVALIDATE, 1u);
    cmd_add_reg(cmd, &clen, GPUREG_TEXUNIT_CONFIG, 0x00011000u);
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

    /* Viewport, scissor, depthmap & fragop defaults */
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
    cmd_add_reg(cmd, &clen, GPUREG_FACECULLING_CONFIG, 0u);
    cmd_add_reg(cmd, &clen, GPUREG_COLOR_OPERATION,    0x00E40000u);
    cmd_add_reg(cmd, &clen, GPUREG_BLEND_FUNC,         0x76760000u); /* SRC_ALPHA / 1-SRC_ALPHA */
    cmd_add_reg(cmd, &clen, GPUREG_LOGIC_OP,           3u);          /* GPU_LOGICOP_COPY */
    cmd_add_reg(cmd, &clen, GPUREG_FRAGOP_ALPHA_TEST,  0u);
    cmd_add_reg(cmd, &clen, GPUREG_STENCIL_TEST,       0u);
    cmd_add_reg(cmd, &clen, GPUREG_DEPTH_COLOR_MASK,   0x00001F71u);

    /* Lighting disabled on PICA (DS lighting computed in common/bifrost_gxfifo.c) */
    cmd_add_reg(cmd, &clen, GPUREG_LIGHTING_ENABLE0, 0u);
    cmd_add_reg(cmd, &clen, GPUREG_LIGHTING_ENABLE1, 0u);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 0u, 0x00000000u);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 1u, 0x00000000u);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 2u, 0x00000000u);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 3u, 0xFFFFFFFFu);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 4u, 0x00000000u);
    cmd_add_texenv_passthrough(cmd, &clen, GPUREG_TEXENV1_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, GPUREG_TEXENV2_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, GPUREG_TEXENV3_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, GPUREG_TEXENV4_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, GPUREG_TEXENV5_SOURCE);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV_UPDATE_BUFFER, 0u);
    cmd_add_reg(cmd, &clen, GPUREG_TEXENV_BUFFER_COLOR,  0u);

    /* Upload 3-attribute vertex shader (pos, color, texcoord0) */
    cmd_add_reg(cmd, &clen, GPUREG_VSH_CODETRANSFER_CONFIG, 0u);
    cmd_add_burst(cmd, &clen, GPUREG_VSH_CODETRANSFER_DATA, VSH_CODE_WORDS, VSH_CODE, 0u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_CODETRANSFER_END, 1u);

    cmd_add_reg(cmd, &clen, GPUREG_VSH_OPDESCS_CONFIG, 0u);
    cmd_add_burst(cmd, &clen, GPUREG_VSH_OPDESCS_DATA, VSH_OPDESCS_WORDS, VSH_OPDESCS, 0u);

    cmd_add_reg(cmd, &clen, GPUREG_VSH_ENTRYPOINT, 0x7FFF0000u | VSH_MAIN_OFFSET);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_COM_MODE,   0u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_NUM_ATTR,   2u); /* 3 inputs: v0=pos, v1=color, v2=tc0 */
    cmd_add_masked(cmd, &clen, 0x0229u, 0xAu, 0x00000000u); /* GEOSTAGE_CONFIG: off */
    cmd_add_reg(cmd, &clen, 0x0252u, 0u);                   /* GSH_MISC0 */
    cmd_add_reg(cmd, &clen, 0x0254u, 0u);                   /* GSH_MISC1 */
    cmd_add_reg(cmd, &clen, 0x0289u, 0x08000100u);          /* GSH_INPUTBUFFER_CONFIG: disable GSH */
    cmd_add_masked(cmd, &clen, GPUREG_VSH_INPUTBUFFER_CONFIG, 0xBu, 0xA0000002u);
    cmd_add_reg(cmd, &clen, 0x02B0u, 0x7FFF0000u);          /* VSH_BOOLUNIFORM */
    cmd_add_reg(cmd, &clen, GPUREG_VSH_ATTRIBUTES_PERMUTATION_LOW,  0x00000210u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_ATTRIBUTES_PERMUTATION_HIGH, 0x00000000u);

    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTMAP_TOTAL,  3u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_OUTMAP_TOTAL1, 2u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_OUTMAP_TOTAL2, 2u);
    cmd_add_reg(cmd, &clen, GPUREG_VSH_OUTMAP_MASK,  0x00000007u);
    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTMAP_O0,     0x03020100u); /* pos: x,y,z,w */
    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTMAP_O1,     0x0B0A0908u); /* clr: r,g,b,a */
    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTMAP_O2,     0x1F1F0D0Cu); /* tc0: u,v */
    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTATTR_MODE,  0u);
    cmd_add_reg(cmd, &clen, GPUREG_SH_OUTATTR_CLOCK, 0x00000103u);

    for (uint32_t i = 0u; i < VSH_CONST_COUNT; i++) {
        cmd_add_reg(cmd, &clen, GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | VSH_CONSTS[i].reg);
        cmd_add_burst(cmd, &clen, GPUREG_VSH_FLOATUNIFORM_DATA, 4u, VSH_CONSTS[i].d, 0u);
    }

    /* Bind BifrostTriVertex VBO (stride 36 B: v0=3f, v1=4f, v2=2f) */
    if (nverts >= 3u && nbatches > 0u) {
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFERS_LOC,         PICA_VBO_PA >> 3u);
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFERS_FORMAT_LOW,  0x000007FBu);
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFERS_FORMAT_HIGH, 0x20000000u); /* 3 attributes */
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFER0_OFFSET,      0u);
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFER0_CONFIG1,     0x00000210u);
        cmd_add_reg(cmd, &clen, GPUREG_ATTRIBBUFFER0_CONFIG2,     (3u << 28u) | (36u << 16u));

        /* Clear stale TwlBg attribute buffers 1..11 (0x0206..0x0226) */
        for (uint32_t r = 0x0206u; r <= 0x0226u; r++) {
            cmd_add_reg(cmd, &clen, r, 0u);
        }

        cmd_add_masked(cmd, &clen, GPUREG_PRIMITIVE_CONFIG, 0x1u, 1u);
        cmd_add_masked(cmd, &clen, GPUREG_PRIMITIVE_CONFIG, 0x2u, 0u); /* GPU_TRIANGLES */
        cmd_add_reg(cmd, &clen, GPUREG_PRIMITIVE_CONFIG,    2u);       /* 3 outputs - 1 */
        cmd_add_reg(cmd, &clen, GPUREG_INDEXBUFFER_CONFIG,  0x80000000u);

        /* Lazy state trackers across batches */
        BifrostMtx4x4 active_proj;
        uint32_t has_proj      = 0u;
        uint32_t cur_cull      = 0xFFFFFFFFu;
        uint32_t cur_depthmask = 0xFFFFFFFFu;
        uint32_t cur_alphatest = 0xFFFFFFFFu;
        uint32_t cur_colorop   = 0xFFFFFFFFu;
        uint32_t cur_tex_slot  = 0xFFFFFFFEu; /* 0xFF = untextured */
        uint32_t cur_pmode     = 0xFFFFFFFFu;

        for (size_t b = 0u; b < nbatches; b++) {
            const BifrostDrawBatch *batch = &batches[b];
            if (batch->vert_count < 3u) {
                continue;
            }

            uint32_t attr = batch->polygon_attr;
            uint32_t show_front = (attr & GX_POLYATTR_FRONT) != 0u;
            uint32_t show_back  = (attr & GX_POLYATTR_BACK) != 0u;
            if (!show_front && !show_back) {
                continue;
            }

            if (!has_proj || memcmp(&active_proj, &batch->proj, sizeof(active_proj)) != 0) {
                active_proj = batch->proj;
                has_proj = 1u;
                float gl_proj[4][4];
                uint32_t pica_proj[4][4];
                bifrost_gx_build_pica_projection(&batch->proj, aspect, gl_proj);
                load_pica_tilted_projection(pica_proj, gl_proj);
                cmd_add_reg(cmd, &clen, GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | VSH_UNIF_PROJ_REG);
                cmd_add_burst(cmd, &clen, GPUREG_VSH_FLOATUNIFORM_DATA, 16u, &pica_proj[0][0], 0u);
            }

            uint32_t want_cull = (show_front && show_back) ? 0u : (show_front ? 2u : 1u);
            if (want_cull != cur_cull) {
                cur_cull = want_cull;
                cmd_add_reg(cmd, &clen, GPUREG_FACECULLING_CONFIG, want_cull);
            }

            uint32_t alpha5 = (attr >> GX_POLYATTR_ALPHA_SHIFT) & 0x1Fu;
            uint32_t translucent = (alpha5 >= 1u && alpha5 <= 30u) ? 1u : 0u;
            uint32_t depth_eq = (attr & GX_POLYATTR_DEPTH_EQUAL) ? 1u : 0u;
            uint32_t depth_wr = (translucent && !(attr & GX_POLYATTR_TRANS_DEPTH_WRITE)) ? 0u : 1u;
            uint32_t want_depthmask = (depth_wr ? 0x00001F01u : 0x00000F01u) |
                                      (depth_eq ? 0x20u : 0x70u);
            if (want_depthmask != cur_depthmask) {
                cur_depthmask = want_depthmask;
                cmd_add_reg(cmd, &clen, GPUREG_DEPTH_COLOR_MASK, want_depthmask);
            }

            uint8_t ts = tex_slot[b];
            uint32_t want_tex = (uint32_t)ts;
            uint32_t want_pmode = (ts != 0xFFu) ? ((attr >> GX_POLYATTR_MODE_SHIFT) & 3u) : 0xFFu;
            if (want_tex != cur_tex_slot || want_pmode != cur_pmode) {
                cur_tex_slot = want_tex;
                cur_pmode = want_pmode;
                if (ts != 0xFFu) {
                    const BifrostPicaTexSlot *s = &tc->slots[ts];
                    uint32_t tex_regs[5] = {
                        0u,
                        s->dim_reg,
                        s->param_reg,
                        0u,
                        VRAM_VA_TO_PA(s->vram_va) >> 3u
                    };
                    cmd_add_reg(cmd, &clen, GPUREG_TEXUNIT_CONFIG, 0x00011001u);
                    cmd_add_burst(cmd, &clen, GPUREG_TEXUNIT0_BORDER_COLOR, 5u, tex_regs, 1u);
                    cmd_add_reg(cmd, &clen, GPUREG_TEXUNIT0_TYPE, (uint32_t)s->pica_fmt);

                    if (want_pmode == GX_POLYATTR_MODE_DECAL) {
                        cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 0u, 0x00000303u);
                        cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 1u, 0x00000200u);
                        cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 2u, 0x00000004u);
                    } else {
                        cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 0u, 0x00030003u);
                        cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 1u, 0x00000000u);
                        cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 2u, 0x00010001u);
                    }
                } else {
                    cmd_add_reg(cmd, &clen, GPUREG_TEXUNIT_CONFIG, 0x00011000u);
                    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 0u, 0x00000000u);
                    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 1u, 0x00000000u);
                    cmd_add_reg(cmd, &clen, GPUREG_TEXENV0_SOURCE + 2u, 0x00000000u);
                }
            }

            uint32_t want_alphatest = (ts != 0xFFu) ? 0x00000061u : 0u; /* GREATER 0 */
            if (want_alphatest != cur_alphatest) {
                cur_alphatest = want_alphatest;
                cmd_add_reg(cmd, &clen, GPUREG_FRAGOP_ALPHA_TEST, want_alphatest);
            }

            uint32_t want_colorop = (ts != 0xFFu || translucent) ? 0x00E40100u : 0x00E40000u;
            if (want_colorop != cur_colorop) {
                cur_colorop = want_colorop;
                cmd_add_reg(cmd, &clen, GPUREG_COLOR_OPERATION, want_colorop);
            }

            /* Draw batch */
            cmd_add_reg(cmd, &clen, GPUREG_RESTART_PRIMITIVE,   1u);
            cmd_add_reg(cmd, &clen, GPUREG_NUMVERTICES,         batch->vert_count);
            cmd_add_reg(cmd, &clen, 0x022Au,                    batch->first_vert);
            cmd_add_masked(cmd, &clen, 0x0253u,                 0x1u, 1u);
            cmd_add_masked(cmd, &clen, GPUREG_START_DRAW_FUNC0, 0x1u, 0u);
            cmd_add_reg(cmd, &clen, GPUREG_DRAWARRAYS,          1u);
            cmd_add_masked(cmd, &clen, GPUREG_START_DRAW_FUNC0, 0x1u, 1u);
            cmd_add_masked(cmd, &clen, 0x0253u,                 0x1u, 0u);
            cmd_add_reg(cmd, &clen, 0x0231u,                    1u);
        }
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

    /* 5. Hardware DisplayTransfer from tiled RGBA8 renderbuffer -> linear Top LCD back buffer */
    uint32_t dt_flags = ((format & 7u) << 12u);
    ((twlbg_gx_disptrans_fn_t)TWLBG_GX_DISPTRANS_THUMB)(
        PICA_COLOR_VA, PICA_FB_W, PICA_FB_H,
        left_fb, PICA_FB_W, PICA_FB_H,
        dt_flags
    );
    TELEM->ppf_spins = wait_gx_bit_clear(GX_BUSY_PPF);
}

static void process_incoming_packet(uint8_t pkt_type, const uint8_t *payload, size_t len,
                                    uint32_t *out_gx_pending) {
    if (pkt_type == BIFROST_PKT_TEX_DELTA) {
        bifrost_tex_apply_delta((BifrostTexMemory *)TEX_MEM_VA, payload, len);
        return;
    }
    if (pkt_type == BIFROST_PKT_DL_DEF) {
        bifrost_dl_cache_apply_packet((BifrostDlCache *)DL_CACHE_VA, payload, len);
        return;
    }
    if (pkt_type == BIFROST_PKT_GXFIFO && len >= 4u && len <= BFR1_PAYLOAD_MAX_BYTES) {
        memcpy((void *)BFR1_PAYLOAD_SCRATCH_VA, payload, len);
        TELEM->last_payload_len = (uint32_t)len;
        *out_gx_pending = 1u;
        return;
    }
    if (pkt_type == BIFROST_PKT_BUNDLE) {
        size_t cursor = 0u;
        BifrostSubPacketHeader sub;
        const uint8_t *sub_data = NULL;
        while (bifrost_bundle_next(payload, len, &cursor, &sub, &sub_data)) {
            if (sub.pkt_type != BIFROST_PKT_BUNDLE) {
                process_incoming_packet(sub.pkt_type, sub_data, sub.len, out_gx_pending);
            }
        }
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
        if (!t->initialized) {
            bifrost_gx_init((BifrostGxState *)GX_STATE_VA);
            bifrost_tex_mem_init((BifrostTexMemory *)TEX_MEM_VA);
            bifrost_dl_cache_init((BifrostDlCache *)DL_CACHE_VA);
            memset((void *)PICA_TEX_CACHE_VA, 0, sizeof(BifrostPicaTexCache));
            t->initialized = 1u;
        }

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

        if (st == BIFROST_OK &&
            (hdr.pkt_type == BIFROST_PKT_GXFIFO ||
             hdr.pkt_type == BIFROST_PKT_TEX_DELTA ||
             hdr.pkt_type == BIFROST_PKT_DL_DEF ||
             hdr.pkt_type == BIFROST_PKT_BUNDLE)) {
            uint32_t gx_pending = 0u;
            process_incoming_packet(
                hdr.pkt_type, (const uint8_t *)BFR1_DECODE_TEMP_VA, hdr.payload_len, &gx_pending
            );
            t->bfr1_frame_id   = hdr.frame_id;
            t->bfr1_flags_len  = ((uint32_t)hdr.flags << 16u) | (uint32_t)hdr.payload_len;
            t->bfr1_crc_ok_cnt = t->bfr1_crc_ok_cnt + 1u;
            t->bfr1_hold       = BFR1_HOLD_FRAMES;
            t->last_frame_id   = hdr.frame_id;
            t->last_flags      = (uint32_t)hdr.flags;
            t->last_pkt_type   = (uint32_t)hdr.pkt_type;

            if (gx_pending || t->last_payload_len >= 4u) {
                render_stage4c_pica200(left_fb, format, hdr.flags, t->last_payload_len);
            }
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
