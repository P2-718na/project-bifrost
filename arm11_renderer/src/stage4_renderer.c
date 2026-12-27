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
 *   CPU-cached AXI WRAM (0x00202000..0x002FFFFF, boot-zeroed & unused by TwlBg):
 *     0x00202000 : RTCom + PEEK32 debugger (64 B, reserved)
 *     0x00202040 : BifrostStage4Telemetry (0x00202040..0x00202108)
 *     0x00202120 : BifrostPicaTexCache (128 slots, ~4 KB)
 *     0x00204000 : BifrostGxState (4,128 B)
 *     0x00206000 : BifrostDrawBatch batches[450] (37,800 B)
 *     0x0020F400 : uint8_t batch_tex_slot[450] (450 B)
 *     0x00210000 : BFR1_DECODE_TEMP_VA (64 KB)
 *     0x00220000 : BFR1_PAYLOAD_SCRATCH_VA (64 KB)
 *     0x00230000 : BifrostTexMemory (622,620 B: 512 KB tex + 96 KB pltt)
 *     0x002C9000 : BifrostDlCache   (201,740 B: 192 KB pool + 256 slots)
 *   VRAM Bank A & B (allocated formally via TwlBg ExpHeap::Alloc 0x0011045D,
 *   align 0x80, so HOME menu never collides with our buffers):
 *     Bank A (0x0012BDB8, ~1,065.5 KB free at boot):
 *       Color Renderbuffer : 0x5DC00 B (375 KB, 240x400 RGBA8 tiled)
 *       Depth Renderbuffer : 0x5DC00 B (375 KB, 240x400 D24S8 tiled)
 *       Command List       : 0x10000 B (64 KB, steps down to 32 KB)
 *       Texture Pool A     : 0x3C000 B (240 KB, steps down 192/128/64 KB)
 *     Bank B (0x0012BE10, ~853.5 KB free at boot):
 *       Primary VBO        : 0x60000 B (384 KB = 16,384 verts = 5,461 tris @ 24 B)
 *       Texture Pool B     : 0x50000 B (320 KB spill pool; total 560 KB,
 *                            leaves ~149.5 KB officially free for HOME menu)
 */

#include <stdint.h>
#include <stddef.h>
#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "bifrost_texture.h"
#include "bifrost_dl_cache.h"
#include "vshader_pica.h"

#define TWLBG_ORIG_SWAP_FN_THUMB       0x001088C1u
#define TWLBG_FLUSH_DCACHE_THUMB       0x001093DDu
#define TWLBG_INVALIDATE_DCACHE_THUMB  0x001127F9u /* svc 0x52: svcInvalidateProcessDataCache */
#define TWLBG_EXPHEAP_ALLOC_THUMB      0x0011045Du /* ExpHeap::Alloc(wrapper, sz, align, grp, mode, reuse) */
#define TWLBG_GX_MEMFILL_THUMB         0x0010C2FDu
#define TWLBG_GX_CMDLIST_THUMB         0x0010C339u
#define TWLBG_GX_DISPTRANS_THUMB       0x0010C391u

/* Verified TwlBg_n3ds ARM32 SVC wrappers (NO +1 Thumb bit!) & LGYFB main-loop state:
 *   - 0x00112030: svc 0x28 (svcGetSystemTick)
 *   - 0x00110A88: svc 0x24 (svcWaitSynchronization1; lgyfb_event is Sticky/manual-reset,
 *                 explicitly cleared by svc 0x19 @ 0x00103DF2, so timeout=0 is non-consuming)
 *   - 0x0012A4B4: *(u32*)(0x0012A480 + 0x34) -> pointer to Handle lgyfb_event (0x00103E88)
 *   - 0x0012A4B8: *(u64*)(0x0012A480 + 0x38) -> exact svcGetSystemTick() recorded by TwlBg
 *                 (0x00111DD6 -> 0x00103E70) when LGYFB wakes on DS VBlank
 *   - 0x00127324: post-frame callback called by 0x00103EEC @ 0x00111E86 AFTER 0x00106480
 *                 (3DS LCD VSync wait). Because 3DS LCD (~59.832 Hz) and DS PPU (59.826 Hz)
 *                 drift in phase, post-frame work MUST be bounded against DS VBlank! */
#define TWLBG_SVC_WAIT_SYNC1_ARM       0x00110A88u /* svc 0x24 */
#define TWLBG_SVC_GET_TICK_ARM         0x00112030u /* svc 0x28 */
#define TWLBG_VSYNC_YIELD_THUMB        0x001088D1u /* 0x001088D0 -> 0x001093AC: svcSleepThread(0LL) */
#define TWLBG_POST_FRAME_CB_PTR        0x00127324u
#define TWLBG_LGY_EVENT_PTR_VA         0x0012A4B4u
#define TWLBG_LGY_WAKE_TICK_VA         0x0012A4B8u
#define TWLBG_PDC_VSYNC_CNT0_VA        0x0012CB90u /* 0x0012CB80 + 0x10 (PDC0 Top VSync counter) */
#define TWLBG_PDC_VSYNC_CNT1_VA        0x0012CB94u /* 0x0012CB80 + 0x14 (PDC1 Bot VSync counter) */

#define TEX_BAND_SCRATCH_VA            0x002FB000u /* 16 KB cached AXI WRAM (up to 512x8 RGBA8) */
#define TEX_BAND_SCRATCH_BYTES         0x00004000u
#define PROBE_STATE_VA                 0x002FF000u

/* Hardware-verified ceilings on physical New 3DS (268,111,856 Hz Core 0, 1 DS frame = 4,481,520 ticks = 16.715 ms):
 *   - bifrost_swap_hook (0x00106090 VBlank): 2.50 ms max scroll-free (SwPeak measured 0.57 ms)
 *   - bifrost_vsync_hook (0x00103E18 pre-VSync): runs AFTER LGYFB service (0x001054DC) +
 *     svcClearEvent (0x00103DF2) at t ~= 2.2 ms, utilizing the 3DS LCD VSync wait idle period
 *     so rendering NEVER stalls when 3DS VSync lands late (14.5..19 ms) in the DS frame!
 *   - bifrost_post_frame_cb (0x00127324 post-VSync): opportunistic 2.50 ms bonus slice only
 *     when unfinished multi-slice work remains and 3DS VSync woke early (< 11.00 ms). */
#define SWAP_BUDGET_WARN_TICKS              670280u     /* 2.50 ms @ 268,111,856 Hz */
#define CB_BUDGET_WARN_TICKS                1608671u    /* 6.00 ms @ 268,111,856 Hz */
#define DS_FRAME_SOFT_DEADLINE_TICKS        3887622u    /* 14.50 ms from DS LGYFB wakeup */
#define DS_FRAME_DRAW_LIGHT_DEADLINE_TICKS  3619510u    /* 13.50 ms from DS LGYFB wakeup */
#define DS_FRAME_DRAW_HEAVY_DEADLINE_TICKS  3431832u    /* 12.80 ms from DS LGYFB wakeup */
#define DS_FRAME_BONUS_SOFT_DEADLINE_TICKS  2949230u    /* 11.00 ms for post-VSync bonus slice */
#define DS_FRAME_BONUS_DRAW_DEADLINE_TICKS  2681119u    /* 10.00 ms for post-VSync bonus draw */
#define SLICE_SOFT_BUDGET_TICKS             1072447u    /* 4.00 ms primary pre-VSync slice */
#define SLICE_BONUS_BUDGET_TICKS            670280u     /* 2.50 ms bonus post-VSync slice */
#define SLICE_DL_GUARD_TICKS                857958u     /* 3.20 ms per primary callback */
#define SLICE_DRAW_HEAVY_GUARD_TICKS        482601u     /* 1.80 ms per callback (nverts > 1024) */
#define SLICE_DRAW_LIGHT_GUARD_TICKS        750713u     /* 2.80 ms per callback (nverts <= 1024) */

enum {
    PIPE_STAGE_IDLE   = 0u,
    PIPE_STAGE_GXFIFO = 1u,
    PIPE_STAGE_TEX    = 2u,
    PIPE_STAGE_DRAW   = 3u
};

#define LGYFB1_ACTIVE_VA_PTR      0x0012A5FCu
#define LGYFB1_FALLBACK_VA        0x1F3A8180u
#define BFR1_PAYLOAD_MAX_BYTES    65535u
#define BFR1_HOLD_FRAMES          6u

/* Cached AXI WRAM allocations (0x00200000..0x002FFFFF, unused by TwlBg_n3ds) */
#define PICA_TEX_CACHE_VA         0x00202120u
#define GX_STATE_VA               0x00204000u
#define BATCH_BUF_VA              0x00206000u
#define BATCH_TEX_SLOT_VA         0x0020F400u
#define BFR1_DECODE_TEMP_VA       0x00210000u
#define BFR1_PAYLOAD_SCRATCH_VA   0x00220000u
#define TEX_MEM_VA                0x00230000u
#define DL_CACHE_VA               0x002C9000u

#define MAX_BATCHES               450u

/* TwlBg_n3ds nn::fnd::ExpHeap wrappers & inner 'EXPH' headers */
#define TWLBG_BANK_A_WRAPPER_VA   0x0012BDB8u
#define TWLBG_BANK_B_WRAPPER_VA   0x0012BE10u
#define TWLBG_BANK_A_EXPHEAP_VA   0x0012BDD0u
#define TWLBG_BANK_B_EXPHEAP_VA   0x0012BE28u

/* Dynamic ExpHeap::Alloc buffer sizes (PA = VA - 0x07000000) */
#define PICA_RB_SIZE              0x0005DC00u /* 240 * 400 * 4 = 384,000 B exact */
#define PICA_CMD_PREF_WORDS       16384u      /* 64 KB */
#define PICA_CMD_MIN_WORDS        8192u       /* 32 KB */
#define PICA_TEX_SLOT_NONE        0xFFu
#define PICA_TEX_SLOT_NEED_RESET  0xFEu
#define PICA_TEX_SCRATCH_MAX      (256u * 256u * 4u) /* 256 KB inside allocated depth_va */
#define PICA_VBO_PREF_BYTES       0x00060000u /* 384 KB = 16,384 verts (5,461 tris @ 24 B) */
#define PICA_TEX_PREF_BYTES       0x0003C000u /* 240 KB Bank A primary pool */
#define PICA_TEX2_PREF_BYTES      0x00050000u /* 320 KB Bank B spill pool (560 KB total) */

_Static_assert(BATCH_BUF_VA + MAX_BATCHES * sizeof(BifrostDrawBatch) <= BATCH_TEX_SLOT_VA,
               "BATCH_BUF overlaps BATCH_TEX_SLOT");
_Static_assert(TEX_MEM_VA + sizeof(BifrostTexMemory) <= DL_CACHE_VA,
               "TEX_MEM overlaps DL_CACHE");
_Static_assert(DL_CACHE_VA + sizeof(BifrostDlCache) <= TEX_BAND_SCRATCH_VA,
               "DL_CACHE overlaps TEX_BAND_SCRATCH");
_Static_assert(TEX_BAND_SCRATCH_VA + TEX_BAND_SCRATCH_BYTES <= PROBE_STATE_VA,
               "TEX_BAND_SCRATCH overlaps PROBE_STATE");

#define VRAM_VA_TO_PA(va)         ((uint32_t)(va) - 0x07000000u)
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
    volatile uint32_t bank_a_free_va;   /* 0x00202098 */
    volatile uint32_t bank_a_free_sz;   /* 0x0020209C */
    volatile uint32_t bank_b_free_va;   /* 0x002020A0 */
    volatile uint32_t bank_b_free_sz;   /* 0x002020A4 */
    volatile uint32_t stage_marker;     /* 0x002020A8 */
    volatile uint32_t tex_pool_va;      /* 0x002020AC */
    volatile uint32_t tex_pool_size;    /* 0x002020B0 */
    volatile uint32_t active_gate;      /* 0x002020B4 */
    volatile uint32_t diag_hold;        /* 0x002020B8 */
    volatile uint32_t prev_left_fb;     /* 0x002020BC */
    volatile uint32_t timeout_hits;     /* 0x002020C0 */
    volatile uint32_t vbo_va;           /* 0x002020C4 */
    volatile uint32_t vbo_max_verts;    /* 0x002020C8 */
    volatile uint32_t color_va;         /* 0x002020CC */
    volatile uint32_t depth_va;         /* 0x002020D0 */
    volatile uint32_t cmd_va;           /* 0x002020D4 */
    volatile uint32_t cmd_max_words;    /* 0x002020D8 */
    volatile uint32_t cmd_trunc_hits;   /* 0x002020DC */
    volatile uint32_t tex_pool_resets;  /* 0x002020E0 */
    /* Post-frame pipeline telemetry (exact offsets match NDS PEEK32 presets 21..25):
     *   0x002020E4 (HUD: Core1Rc) -> probe_peak_ticks   (peak post-frame callback ticks)
     *   0x002020E8 (HUD: WrkRc)   -> probe_slice_yields (cumulative cooperative yields)
     *   0x002020EC (HUD: WrkCore) -> probe_last_ticks   (most recent post-frame cb ticks)
     *   0x002020F0 (HUD: WrkRuns) -> probe_worker_runs  (completed rendered frames)
     *   0x002020F4 (HUD: ClkTick) -> probe_loop_ticks   (one-time 1M-iter clock probe) */
    volatile uint32_t probe_peak_ticks;   /* 0x002020E4 (HUD: CbPeak)  */
    volatile uint32_t probe_slice_yields; /* 0x002020E8 (HUD: Yields)  */
    volatile uint32_t probe_last_ticks;   /* 0x002020EC (HUD: CbLast)  */
    volatile uint32_t probe_worker_runs;  /* 0x002020F0 (HUD: RndFrm)  */
    volatile uint32_t probe_loop_ticks;   /* 0x002020F4 (HUD: ClkTick) */
    volatile uint32_t swap_peak_ticks;    /* 0x002020F8 (HUD: SwPeak)  */
    volatile uint32_t swap_last_ticks;    /* 0x002020FC (HUD: SwLast)  */
    volatile uint32_t span_peak_ticks;    /* 0x00202100 (HUD: SpanPk)  */
    volatile uint32_t late_vsync_skips;   /* 0x00202104 (HUD: LateSkp) */
} BifrostStage4Telemetry;

typedef struct {
    volatile uint32_t orig_post_cb;
    uint32_t stage;
    uint32_t has_rendered_frame;
    uint32_t gx_pending;
    uint32_t last_st;
    uint32_t holding;
    uint32_t render_flags;
    uint32_t render_payload_len;
    uint32_t render_gate;
    size_t   nverts;
    size_t   nbatches;
    size_t   tex_idx;
    uint32_t tex_pass;
    uint32_t cb_calls;
    uint32_t swap_over_sticky;
    uint32_t cb_over_sticky;
    uint32_t late_skip_hold;
    uint32_t last_swap_start_tick;

    /* Deferred BFR1 packet staging & cooperative ingest state */
    BifrostPacketHeader rx_hdr;
    BifrostPacketHeader last_ok_hdr;
    uint8_t  has_ok_hdr;
    uint8_t  rx_staged;
    uint8_t  ingest_active;
    uint8_t  ingest_sub_type;
    uint8_t  pre_vsync_ran;
    uint32_t ingest_prev_flags;
    uint32_t ingest_gx_rx;
    size_t   ingest_top_off;
    size_t   ingest_sub_base;
    size_t   ingest_sub_len;
    size_t   ingest_sub_cursor;

    /* Cooperative 8-row-band texture upload state (uses 16 KB AXI WRAM scratch) */
    uint8_t  tex_uploading;
    uint8_t  tex_upload_slot;
    uint8_t  tex_use_pool2;
    uint8_t  tex_use_rgba4;
    uint8_t  tex_in_place;
    uint8_t  tex_pad0;
    uint16_t tex_y0;
    uint16_t tex_w;
    uint16_t tex_h;
    uint32_t tex_va;
    uint32_t tex_bytes;
    uint32_t tex_alloc_bytes;
    uint32_t tex_param;
    uint32_t tex_pltt;

    BifrostGxSliceCursor gx_cursor;
} BifrostPipeState;

#define PIPE_STATE ((BifrostPipeState *)PROBE_STATE_VA)

_Static_assert(PROBE_STATE_VA + sizeof(BifrostPipeState) <= 0x00300000u,
               "PIPE_STATE exceeds 1 MB AXI WRAM");

#define TELEM ((BifrostStage4Telemetry *)0x00202040u)

_Static_assert(0x00202040u + sizeof(BifrostStage4Telemetry) <= PICA_TEX_CACHE_VA,
               "TELEM overlaps PICA_TEX_CACHE");

#define PICA_TEX_CACHE_SLOTS 128u

typedef struct {
    uint32_t teximage_param;
    uint32_t pltt_base;
    uint32_t vram_va;
    uint32_t alloc_bytes;
    uint32_t dim_reg;        /* (width << 16) | height */
    uint32_t param_reg;      /* wrap S/T + GPU_NEAREST */
    uint32_t last_used_tick; /* frame_tick when last matched/uploaded */
    uint16_t pica_fmt;       /* 2=RGBA5551, 4=RGBA4 */
    uint8_t  used;
    uint8_t  dirty;
} BifrostPicaTexSlot; /* 32 bytes exact */

_Static_assert(sizeof(BifrostPicaTexSlot) == 32u, "BifrostPicaTexSlot must be 32 bytes");

typedef struct {
    BifrostPicaTexSlot slots[PICA_TEX_CACHE_SLOTS]; /* 4,096 B */
    uint32_t pool_base;
    uint32_t pool_size;
    uint32_t pool_used;
    uint32_t pool2_base;
    uint32_t pool2_size;
    uint32_t pool2_used;
    uint32_t active_count;
    uint32_t next_evict;
    uint32_t frame_tick;
} BifrostPicaTexCache;

_Static_assert(PICA_TEX_CACHE_VA + sizeof(BifrostPicaTexCache) <= GX_STATE_VA,
               "PICA_TEX_CACHE overlaps GX_STATE");

typedef void (*twlbg_swap_fn_t)(
    uint32_t screen, uint32_t buf_idx, uint32_t left_fb, uint32_t right_fb,
    uint32_t stride, uint32_t format, uint32_t active_idx
);
typedef void (*twlbg_flush_dcache_fn_t)(uint32_t addr, uint32_t size);
typedef uint32_t (*twlbg_expheap_alloc_fn_t)(
    uint32_t wrapper_va, uint32_t size, uint32_t align,
    uint32_t group_id, uint32_t alloc_mode, uint32_t reuse
);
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
typedef int32_t (*twlbg_svc_wait_sync1_fn_t)(uint32_t handle, int64_t timeout_ns);
typedef uint64_t (*twlbg_svc_get_tick_fn_t)(void);
typedef void (*twlbg_post_cb_fn_t)(void);

static inline uint32_t get_sys_tick32(void) {
    return (uint32_t)((twlbg_svc_get_tick_fn_t)TWLBG_SVC_GET_TICK_ARM)();
}

/* Yields Core 0 via TwlBg_n3ds 0x001088D0 -> 0x001093AC -> svcSleepThread(0LL)
 * so LGYFB / PDC / GX IRQ worker threads are never starved across DS Scanline 0
 * (t = 4.51 ms) or during active scanout. */
static inline void yield_core0(void) {
    ((twlbg_post_cb_fn_t)TWLBG_VSYNC_YIELD_THUMB)();
}

/* Non-consuming poll of TwlBg_n3ds's sticky LGYFB ready event (*(u32*)(*(u32*)0x0012A4B4)).
 * Returns true if the next DS frame has ALREADY arrived while 0x00106480 waited for 3DS VSync. */
static inline bool lgyfb_ready_now(void) {
    uint32_t ptr = *(volatile uint32_t *)TWLBG_LGY_EVENT_PTR_VA;
    if (ptr < 0x00128000u || ptr >= 0x0012E160u || (ptr & 3u) != 0u) {
        return false;
    }
    uint32_t h = *(volatile uint32_t *)ptr;
    if (h == 0u) {
        return false;
    }
    return ((twlbg_svc_wait_sync1_fn_t)TWLBG_SVC_WAIT_SYNC1_ARM)(h, 0LL) == 0;
}

/* Resolves the exact DS LGYFB VBlank wakeup tick for the current TwlBg frame. */
static inline uint32_t get_ds_frame_anchor_tick(const BifrostPipeState *ps) {
    uint32_t lgy_wake = *(volatile uint32_t *)TWLBG_LGY_WAKE_TICK_VA;
    /* TwlBg records 0x0012A4B8 ~1.6 ms before bifrost_swap_hook; sanity-check delta <= 6.0 ms */
    if ((ps->last_swap_start_tick - lgy_wake) <= 1608671u) {
        return lgy_wake;
    }
    return ps->last_swap_start_tick - 428979u; /* fallback: swap_start - 1.60 ms */
}

typedef struct {
    uint32_t cb_start_tick;
    uint32_t cb_budget_ticks;
    uint32_t ds_anchor_tick;
    uint32_t ds_deadline_ticks;
} BifrostYieldCtx;

static bool pipe_should_yield(void *user) {
    const BifrostYieldCtx *yc = (const BifrostYieldCtx *)user;
    yield_core0();
    uint32_t now = get_sys_tick32();
    return ((now - yc->cb_start_tick) >= yc->cb_budget_ticks) ||
           ((now - yc->ds_anchor_tick) >= yc->ds_deadline_ticks);
}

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
        while (nw >= 4u) {
            uint32_t v0 = ws[0];
            uint32_t v1 = ws[1];
            uint32_t v2 = ws[2];
            uint32_t v3 = ws[3];
            wd[0] = v0;
            wd[1] = v1;
            wd[2] = v2;
            wd[3] = v3;
            ws += 4;
            wd += 4;
            nw -= 4u;
        }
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
    if (((((uintptr_t)pa | (uintptr_t)pb) & 3u) == 0u) && (n >= 4u)) {
        const uint32_t *wa = (const uint32_t *)pa;
        const uint32_t *wb = (const uint32_t *)pb;
        size_t nw = n >> 2u;
        while (nw-- > 0u) {
            if (*wa != *wb) {
                pa = (const uint8_t *)wa;
                pb = (const uint8_t *)wb;
                for (size_t k = 0u; k < 4u; k++) {
                    if (pa[k] != pb[k]) {
                        return (int)pa[k] - (int)pb[k];
                    }
                }
            }
            wa++;
            wb++;
        }
        pa = (const uint8_t *)wa;
        pb = (const uint8_t *)wb;
        n &= 3u;
    }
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
static inline void cmd_add_masked(uint32_t *buf, uint32_t *len, uint32_t max_words,
                                  uint32_t reg, uint32_t mask, uint32_t val) {
    uint32_t i = *len;
    if (i + 2u > max_words) return;
    buf[i + 0u] = val;
    buf[i + 1u] = ((mask & 0xFu) << 16u) | (reg & 0x3FFu);
    *len = i + 2u;
}

static inline void cmd_add_reg(uint32_t *buf, uint32_t *len, uint32_t max_words,
                               uint32_t reg, uint32_t val) {
    cmd_add_masked(buf, len, max_words, reg, 0xFu, val);
}

static void cmd_add_burst(uint32_t *buf, uint32_t *len, uint32_t max_words,
                          uint32_t reg, uint32_t count, const uint32_t *vals, uint32_t incr) {
    if (count == 0u) return;
    uint32_t i = *len;
    uint32_t need = 1u + count + ((count & 1u) ? 0u : 1u);
    if (i + need > max_words) return;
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

static void cmd_add_texenv_passthrough(uint32_t *buf, uint32_t *len, uint32_t max_words,
                                       uint32_t base_reg) {
    cmd_add_reg(buf, len, max_words, base_reg + 0u, 0x000F000Fu); /* SOURCE:   GPU_PREVIOUS */
    cmd_add_reg(buf, len, max_words, base_reg + 1u, 0x00000000u); /* OPERAND:  SRC_COLOR/SRC_ALPHA */
    cmd_add_reg(buf, len, max_words, base_reg + 2u, 0x00000000u); /* COMBINER: GPU_REPLACE */
    cmd_add_reg(buf, len, max_words, base_reg + 3u, 0x00000000u); /* COLOR */
    cmd_add_reg(buf, len, max_words, base_reg + 4u, 0x00000000u); /* SCALE:    1x */
}

/* Portrait 90-deg tilt + GPU_GEQUAL Z mapping ([-w, 0]), matching ctr_harness */
static void load_pica_tilted_projection(uint32_t out_u32[4][4], const float gl_rows[4][4]) {
    for (int col = 0; col < 4; col++) {
        float rx = gl_rows[0][col];
        float ry = gl_rows[1][col];
        float rz = gl_rows[2][col];
        float rw = gl_rows[3][col];
        /* PICA200 float uniform order is (w, z, y, x).
         * Matches official citro3d Mtx_PerspTilt (GX_TRANSFER_FLIP_VERT(0), det +1). */
        out_u32[0][3 - col] = f32_bits(ry);
        out_u32[1][3 - col] = f32_bits(-rx);
        out_u32[2][3 - col] = f32_bits(0.5f * rz - 0.5f * rw);
        out_u32[3][3 - col] = f32_bits(rw);
    }
}

static uint32_t wait_gx_bit_clear(uint32_t bit_mask, int allow_yield) {
    uint32_t guard = HW_WAIT_TIMEOUT;
    while ((TWLBG_GX_BUSY_MASK & bit_mask) != 0u && --guard > 0u) {
        if (allow_yield && (guard & 255u) == 0u) {
            yield_core0();
        }
    }
    uint32_t spins = HW_WAIT_TIMEOUT - guard;
    if (guard == 0u) {
        TELEM->timeout_hits = TELEM->timeout_hits + 1u;
    }
    return spins;
}

/*
 * Draws an 8x8 diagnostic LED box directly into a linear 240x400 Top-Screen
 * framebuffer (zero GSP calls; survives GPU hangs and raw VRAM_A fallback).
 *   box_idx 0 : Stage Gate   (Cyan=G0, Magenta=G1, Yellow=G2, Green=G3)
 *   box_idx 1 : BFR1 Link    (Green=OK, Yellow=Hold, Orange=NoSync, Red=CRC!)
 *   box_idx 2 : GX Wait/Cmd  (Green=OK, Magenta=CmdTrunc, Yellow=Slow, Red=TIMEOUT!)
 *   box_idx 3 : Stage Code   (Blue=1, Purple=2, Cyan=3, Yellow=4, Orange=5, White=6, Green=7)
 *   box_idx 4 : DL Cache     (Gray=0, Yellow=1..15, Cyan=16..47, Green=48+)
 *   box_idx 5 : Tex/Pltt     (Gray=none, Red=tex-only, Yellow=pltt-only, Cyan=synced/0-up, Green=active)
 */
static void draw_led_box(uint32_t fb_va, uint32_t stride, uint32_t format,
                         uint32_t box_idx, uint32_t rgb24, int flush) {
    if (fb_va < 0x1F000000u || fb_va >= 0x1F600000u || stride < 480u || stride > 1024u) {
        return;
    }
    uint32_t bpp = (stride >= 960u) ? 4u : ((stride >= 720u) ? 3u : 2u);
    (void)format;
    uint8_t r = (uint8_t)((rgb24 >> 16u) & 0xFFu);
    uint8_t g = (uint8_t)((rgb24 >>  8u) & 0xFFu);
    uint8_t b = (uint8_t)(rgb24 & 0xFFu);
    uint16_t rgb565 = (uint16_t)((((uint32_t)r >> 3u) << 11u) |
                                 (((uint32_t)g >> 2u) <<  5u) |
                                 ((uint32_t)b >> 3u));

    uint32_t lx0 = 4u + box_idx * 10u;
    for (uint32_t py = lx0; py < lx0 + 8u; py++) {
        uint8_t *col = (uint8_t *)(fb_va + py * stride);
        for (uint32_t px = 228u; px < 236u; px++) {
            uint8_t *p = col + px * bpp;
            if (bpp == 3u) {
                p[0] = b;
                p[1] = g;
                p[2] = r;
            } else if (bpp == 4u) {
                p[0] = 0xFFu;
                p[1] = b;
                p[2] = g;
                p[3] = r;
            } else {
                *(uint16_t *)p = rgb565;
            }
        }
    }
    if (flush) {
        ((twlbg_flush_dcache_fn_t)TWLBG_FLUSH_DCACHE_THUMB)(fb_va + lx0 * stride, 8u * stride);
    }
}

static uint32_t stage_postcode_color(uint32_t stage) {
    switch (stage) {
        case 1u:  return 0x2979FFu; /* Blue:   CPU GXFIFO */
        case 2u:  return 0xAA00FFu; /* Purple: CPU Tex Decode/Swizzle */
        case 3u:  return 0x00E5FFu; /* Cyan:   GX_MemoryFill / DRAW 11ms-deadline yield */
        case 4u:  return 0xFFD600u; /* Yellow: CmdList / DRAW 1.8ms-guard yield */
        case 5u:  return 0xFF9100u; /* Orange: GX_ProcessCommandList (P3D) */
        case 6u:  return 0xFFFFFFu; /* White:  GX_DisplayTransfer / IDLE waiting for GXFIFO */
        case 7u:  return 0x00E676u; /* Green:  Frame Complete */
        case 8u:  return 0xFF1744u; /* Red:    Top-of-cb >= 14.0ms DS-VBlank deadline skip */
        case 9u:  return 0x00E676u; /* Green:  Top-of-cb lgyfb_ready_now() skip */
        case 10u: return 0x000000u; /* Black:  step_ingest_staged_packet yielded (DL/TEX) */
        default:  return 0x424242u;
    }
}

static void mark_stage_postcode(uint32_t stage) {
    BifrostStage4Telemetry *t = TELEM;
    t->stage_marker = stage;
    if (t->diag_hold > 0u && t->prev_left_fb != 0u && stage != 7u) {
        draw_led_box(t->prev_left_fb, t->top_stride, t->top_format, 3u, stage_postcode_color(stage), 1);
    }
}

static void draw_diag_hud_leds(uint32_t fb_va, uint32_t stride, uint32_t format,
                               int32_t st, uint32_t holding) {
    BifrostStage4Telemetry *t = TELEM;
    const BifrostPipeState *ps = PIPE_STATE;
    if (t->diag_hold == 0u ||
        fb_va < 0x1F000000u || fb_va >= 0x1F600000u || stride < 480u || stride > 1024u) {
        return;
    }
    static const uint32_t k_gate_colors[4] = {
        0x00E5FFu, /* G0: Cyan */
        0xE040FBu, /* G1: Magenta */
        0xFFD600u, /* G2: Yellow */
        0x00E676u  /* G3: Green */
    };
    uint32_t gate = t->active_gate & 3u;
    uint32_t c_gate = k_gate_colors[gate];
    /* In G3 (default on loki.nds), surface permanently sticky budget breaches
     * and live 2-second Cyan pulses whenever DS-VBlank guard skips a late 3DS VSync:
     *   Orange = SwPeak > 2.5 ms, Red = CbPeak > 6.0 ms, White = Both,
     *   Cyan   = Late 3DS VSync skipped cleanly to protect LGYFB scanline phase */
    if (gate == 3u) {
        if (ps->swap_over_sticky && ps->cb_over_sticky) {
            c_gate = 0xFFFFFFu;
        } else if (ps->swap_over_sticky) {
            c_gate = 0xFF9100u;
        } else if (ps->cb_over_sticky) {
            c_gate = 0xFF1744u;
        } else if (ps->late_skip_hold > 0u) {
            c_gate = 0x00E5FFu;
        }
    }
    uint32_t c_link = 0xFF6D00u; /* Orange: NO_SYNC / dropped */
    if (st == BIFROST_OK) {
        c_link = 0x00E676u;      /* Green: fresh valid packet */
    } else if (st == BIFROST_ERR_CRC_MISMATCH) {
        c_link = 0xFF1744u;      /* Red: CRC mismatch! */
    } else if (holding) {
        c_link = 0xFFD600u;      /* Yellow: 6-frame hold */
    }

    uint32_t peak = t->psc_spins;
    if (t->p3d_spins > peak) peak = t->p3d_spins;
    if (t->ppf_spins > peak) peak = t->ppf_spins;
    uint32_t c_wait = 0x00E676u;
    if (t->timeout_hits > 0u || peak >= HW_WAIT_TIMEOUT) {
        c_wait = 0xFF1744u;      /* Red: GX wait timeout hit! */
    } else if (peak >= 100000u) {
        c_wait = 0xFFD600u;      /* Yellow: slow wait spike */
    } else if (t->cmd_trunc_hits > 0u) {
        c_wait = 0xE040FBu;      /* Magenta: command list truncated cleanly */
    }

    const BifrostDlCache *dl_cache = (const BifrostDlCache *)DL_CACHE_VA;
    uint32_t dl_cnt = dl_cache->active_count;
    uint32_t c_dl = 0x424242u;   /* Dark Gray: 0 cached DLs */
    if (dl_cnt >= 48u) {
        c_dl = 0x00E676u;        /* Green: 48+ */
    } else if (dl_cnt >= 16u) {
        c_dl = 0x00E5FFu;        /* Cyan: 16..47 */
    } else if (dl_cnt >= 1u) {
        c_dl = 0xFFD600u;        /* Yellow: 1..15 */
    }

    const BifrostTexMemory *tex_mem = (const BifrostTexMemory *)TEX_MEM_VA;
    const BifrostPicaTexCache *tc   = (const BifrostPicaTexCache *)PICA_TEX_CACHE_VA;
    int has_tex  = (tex_mem->tex_gen > 1u);
    int has_pltt = (tex_mem->pltt_gen > 1u);
    uint32_t c_tex = 0x424242u;  /* Dark Gray: neither tex nor pltt */
    if (has_tex && !has_pltt) {
        c_tex = 0xFF1744u;       /* Red: textures only, palettes missing! */
    } else if (!has_tex && has_pltt) {
        c_tex = 0xFFD600u;       /* Yellow: palettes only, textures missing! */
    } else if (has_tex && has_pltt) {
        c_tex = (tc->active_count > 0u) ? 0x00E676u : 0x00E5FFu;
    }

    draw_led_box(fb_va, stride, format, 0u, c_gate, 0);
    draw_led_box(fb_va, stride, format, 1u, c_link, 0);
    draw_led_box(fb_va, stride, format, 2u, c_wait, 0);
    draw_led_box(fb_va, stride, format, 3u, stage_postcode_color(t->stage_marker), 0);
    draw_led_box(fb_va, stride, format, 4u, c_dl, 0);
    draw_led_box(fb_va, stride, format, 5u, c_tex, 0);
    draw_led_box(fb_va, stride, format, 6u, (t->swap_frames & 1u) ? 0xFFFFFFu : 0x000000u, 0);
    ((twlbg_flush_dcache_fn_t)TWLBG_FLUSH_DCACHE_THUMB)(fb_va + 4u * stride, 68u * stride);
}

static inline uint32_t pica_wrap_mode(bool repeat, bool flip) {
    if (!repeat) return 0u;      /* GPU_CLAMP_TO_EDGE */
    return flip ? 3u : 2u;       /* GPU_MIRRORED_REPEAT : GPU_REPEAT */
}

/* Begins or looks up a cached PICA200 texture in dual-bank pool.
 * Uses per-4KB-block dirty invalidation (in-place refresh) and best-fit stale
 * slot reuse (> 4 frames old) to prevent full-cache wipes on background trickles.
 * Returns 0..127 on immediate cache hit, PICA_TEX_SLOT_NEED_RESET when caller
 * should flush cache and retry pass from batch 0, PICA_TEX_SLOT_NONE on skip,
 * or sets ps->tex_uploading = 1 for cooperative 8-row-band decode+swizzle. */
static uint8_t begin_or_lookup_pica_tex(
    BifrostPipeState *ps,
    BifrostPicaTexCache *tc,
    uint32_t teximage_param,
    uint32_t pltt_base,
    int allow_reset
) {
    BifrostTexInfo info;
    bifrost_tex_parse_param(teximage_param, &info);
    if (info.format == BIFROST_TEX_FMT_NONE) {
        return PICA_TEX_SLOT_NONE;
    }

    uint32_t pixels = (uint32_t)info.width * (uint32_t)info.height;
    /* 16 KB AXI WRAM band scratch holds 8 rows up to width == 512 (512 * 8 * 4 = 16,384 B) */
    if (pixels == 0u ||
        info.width < 8u || info.width > (TEX_BAND_SCRATCH_BYTES / 32u) ||
        info.height < 8u || info.height > 512u ||
        ((info.width & 7u) != 0u) || ((info.height & 7u) != 0u)) {
        return PICA_TEX_SLOT_NONE;
    }

    uint32_t tex_bytes = (pixels * 2u + 15u) & ~15u;
    uint32_t slot_idx  = PICA_TEX_CACHE_SLOTS;
    uint32_t use_pool2 = 0u;
    uint32_t tex_va    = 0u;
    uint32_t alloc_sz  = tex_bytes;
    uint8_t  in_place  = 0u;

    /* 1. Exact key hit (clean -> instant reuse; dirty -> in-place refresh) */
    for (uint32_t i = 0u; i < PICA_TEX_CACHE_SLOTS; i++) {
        BifrostPicaTexSlot *s = &tc->slots[i];
        if (s->used &&
            s->teximage_param == teximage_param &&
            s->pltt_base      == pltt_base) {
            s->last_used_tick = tc->frame_tick;
            if (!s->dirty) {
                return (uint8_t)i;
            }
            if (s->vram_va != 0u && s->alloc_bytes >= tex_bytes) {
                slot_idx = i;
                tex_va   = s->vram_va;
                alloc_sz = s->alloc_bytes;
                in_place = 1u;
                break;
            }
        }
    }

    /* 2. Cache miss: try free slot + dual-bank bump pool, else best-fit stale slot reuse */
    if (!in_place) {
        if (tex_bytes > tc->pool_size && tex_bytes > tc->pool2_size) {
            return PICA_TEX_SLOT_NONE;
        }
        for (uint32_t i = 0u; i < PICA_TEX_CACHE_SLOTS; i++) {
            if (!tc->slots[i].used) {
                slot_idx = i;
                break;
            }
        }
        if (slot_idx < PICA_TEX_CACHE_SLOTS) {
            if (tc->pool_size > 0u && tc->pool_used + tex_bytes <= tc->pool_size) {
                tex_va = tc->pool_base + tc->pool_used;
            } else if (tc->pool2_size > 0u && tc->pool2_used + tex_bytes <= tc->pool2_size) {
                use_pool2 = 1u;
                tex_va = tc->pool2_base + tc->pool2_used;
            }
        }
        if (tex_va == 0u || slot_idx >= PICA_TEX_CACHE_SLOTS) {
            uint32_t best_idx    = PICA_TEX_CACHE_SLOTS;
            uint32_t best_alloc  = 0xFFFFFFFFu;
            uint32_t stale_bytes = 0u;
            for (uint32_t i = 0u; i < PICA_TEX_CACHE_SLOTS; i++) {
                const BifrostPicaTexSlot *s = &tc->slots[i];
                if (s->used && (uint32_t)(tc->frame_tick - s->last_used_tick) > 4u) {
                    stale_bytes += s->alloc_bytes;
                    if (s->alloc_bytes >= tex_bytes && s->alloc_bytes < best_alloc) {
                        best_alloc = s->alloc_bytes;
                        best_idx   = i;
                    }
                }
            }
            if (best_idx < PICA_TEX_CACHE_SLOTS) {
                BifrostPicaTexSlot *rs = &tc->slots[best_idx];
                rs->teximage_param = teximage_param;
                rs->pltt_base      = pltt_base;
                rs->dirty          = 1u;
                rs->last_used_tick = tc->frame_tick;
                slot_idx = best_idx;
                tex_va   = rs->vram_va;
                alloc_sz = rs->alloc_bytes;
                in_place = 1u;
            } else {
                return (allow_reset && stale_bytes >= 0x10000u && stale_bytes >= tex_bytes)
                    ? PICA_TEX_SLOT_NEED_RESET
                    : PICA_TEX_SLOT_NONE;
            }
        }
    }

    ps->tex_uploading   = 1u;
    ps->tex_upload_slot = (uint8_t)slot_idx;
    ps->tex_use_pool2   = (uint8_t)use_pool2;
    ps->tex_use_rgba4   = (info.format == BIFROST_TEX_FMT_A3I5 ||
                           info.format == BIFROST_TEX_FMT_A5I3) ? 1u : 0u;
    ps->tex_in_place    = in_place;
    ps->tex_y0          = 0u;
    ps->tex_w           = (uint16_t)info.width;
    ps->tex_h           = (uint16_t)info.height;
    ps->tex_va          = tex_va;
    ps->tex_bytes       = tex_bytes;
    ps->tex_alloc_bytes = alloc_sz;
    ps->tex_param       = teximage_param;
    ps->tex_pltt        = pltt_base;
    return (uint8_t)slot_idx;
}

/* Stage 3..5: Hardware clear Color+Depth, build PICA200 cmdlist, execute P3D into color_va. */
static void pica_draw_to_color_rb(uint16_t flags, uint32_t gate,
                                  size_t nverts, size_t nbatches) {
    const uint32_t pillarbox = (flags & BIFROST_FLAG_PILLARBOX_4_3) ? 1u : 0u;
    BifrostStage4Telemetry *t = TELEM;
    uint32_t             color_va      = t->color_va;
    uint32_t             depth_va      = t->depth_va;
    uint32_t             cmd_va        = t->cmd_va;
    uint32_t             cmd_max_words = t->cmd_max_words;
    uint32_t             vbo_va        = t->vbo_va;
    if (color_va == 0u || depth_va == 0u || cmd_va == 0u || cmd_max_words < 256u || vbo_va == 0u) {
        return;
    }
    BifrostDrawBatch    *batches  = (BifrostDrawBatch *)BATCH_BUF_VA;
    uint8_t             *tex_slot = (uint8_t *)BATCH_TEX_SLOT_VA;
    BifrostPicaTexCache *tc       = (BifrostPicaTexCache *)PICA_TEX_CACHE_VA;
    uint32_t            *cmd      = (uint32_t *)cmd_va;

    /* 3. Hardware clear Color (RGBA8: distinct tint in G0/G1; navy/black in G2/G3) + Depth=0 */
    mark_stage_postcode(3u);
    uint32_t inner_rgba = (gate == 0u) ? 0x0A2A2AFFu :
                          ((gate == 1u) ? 0x24102EFFu : 0x0C1224FFu);
    uint32_t clear_rgba = pillarbox ? 0x000000FFu : inner_rgba;
    ((twlbg_gx_memfill_fn_t)TWLBG_GX_MEMFILL_THUMB)(
        color_va, color_va + PICA_RB_SIZE, clear_rgba, 0x0201u,
        depth_va, depth_va + PICA_RB_SIZE, 0x00000000u, 0x0201u
    );
    uint32_t psc_spins = wait_gx_bit_clear(GX_BUSY_PSC, 1);
    if (pillarbox) {
        /* Fill tile-row-aligned 320x240 inner viewport (y = 40..359) */
        ((twlbg_gx_memfill_fn_t)TWLBG_GX_MEMFILL_THUMB)(
            color_va + 0x9600u, color_va + 0x54600u, inner_rgba, 0x0201u,
            0u, 0u, 0u, 0u
        );
        psc_spins += wait_gx_bit_clear(GX_BUSY_PSC, 1);
    }
    if (psc_spins > t->psc_spins) {
        t->psc_spins = psc_spins;
    }

    /* G0 and G1 skip PICA200 3D command-list submission entirely */
    if (gate < 2u) {
        return;
    }

    /* 4. Build PICA200 command list (G2 = untextured 3D, G3 = full textured 3D) */
    mark_stage_postcode(4u);
    BifrostAspectMode aspect = pillarbox
        ? BIFROST_ASPECT_PILLARBOX_320x240
        : BIFROST_ASPECT_WIDESCREEN_400x240;

    const uint32_t vp_x = 0u;
    const uint32_t vp_y = pillarbox ? 40u : 0u;
    const uint32_t vp_w = PICA_FB_W;
    const uint32_t vp_h = pillarbox ? 320u : PICA_FB_H;

    uint32_t clen = 0u;

    /* Invalidate FB, disable TwlBg texture unit 0 / earlydepth / fragop clip */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FRAMEBUFFER_INVALIDATE, 1u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXUNIT_CONFIG, 0x00011000u); /* clear cache, disable all units */
    cmd_add_reg(cmd, &clen, cmd_max_words, 0x0062u, 0u);          /* EARLYDEPTH_TEST1: off */
    cmd_add_reg(cmd, &clen, cmd_max_words, 0x0047u, 0u);          /* FRAGOP_CLIP: off */

    /* Renderbuffer setup (240x400 RGBA8 + D24S8) */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_COLORBUFFER_LOC,    VRAM_VA_TO_PA(color_va) >> 3u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DEPTHBUFFER_LOC,    VRAM_VA_TO_PA(depth_va) >> 3u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_COLORBUFFER_FORMAT, 0x00000002u); /* RGBA8 */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DEPTHBUFFER_FORMAT, 0x00000003u); /* D24S8 */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_COLORBUFFER_READ,   0xFu);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_COLORBUFFER_WRITE,  0xFu);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DEPTHBUFFER_READ,   0x3u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DEPTHBUFFER_WRITE,  0x3u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FRAMEBUFFER_BLOCK32, 0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_EARLYDEPTH_TEST2,   0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_RENDERBUF_DIM,      (1u << 24u) | ((PICA_FB_H - 1u) << 12u) | PICA_FB_W);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FRAMEBUFFER_DIM,    (1u << 24u) | ((PICA_FB_H - 1u) << 12u) | PICA_FB_W);

    /* Viewport, scissor, depthmap & fragop defaults */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VIEWPORT_XY,        (vp_y << 16u) | vp_x);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VIEWPORT_WIDTH,     f32_to_f24((float)vp_w * 0.5f));
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VIEWPORT_INVW,      f32_to_f31(2.0f / (float)vp_w) << 1u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VIEWPORT_HEIGHT,    f32_to_f24((float)vp_h * 0.5f));
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VIEWPORT_INVH,      f32_to_f31(2.0f / (float)vp_h) << 1u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_SCISSORTEST_MODE,   3u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_SCISSORTEST_POS,    (vp_y << 16u) | vp_x);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_SCISSORTEST_DIM,    ((vp_y + vp_h - 1u) << 16u) | (vp_x + vp_w - 1u));
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DEPTHMAP_ENABLE,    1u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DEPTHMAP_SCALE,     f32_to_f24(-1.0f));
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DEPTHMAP_OFFSET,    f32_to_f24(0.0f));
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FACECULLING_CONFIG, 0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_COLOR_OPERATION,    0x00E40000u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_BLEND_FUNC,         0x76760000u); /* SRC_ALPHA / 1-SRC_ALPHA */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_LOGIC_OP,           3u);          /* GPU_LOGICOP_COPY */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FRAGOP_ALPHA_TEST,  0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_STENCIL_TEST,       0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DEPTH_COLOR_MASK,   0x00001F71u);

    /* Lighting disabled on PICA (DS lighting computed in common/bifrost_gxfifo.c) */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_LIGHTING_ENABLE0, 0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_LIGHTING_ENABLE1, 0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 0u, 0x00000000u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 1u, 0x00000000u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 2u, 0x00000000u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 3u, 0xFFFFFFFFu);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 4u, 0x00000000u);
    cmd_add_texenv_passthrough(cmd, &clen, cmd_max_words, GPUREG_TEXENV1_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, cmd_max_words, GPUREG_TEXENV2_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, cmd_max_words, GPUREG_TEXENV3_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, cmd_max_words, GPUREG_TEXENV4_SOURCE);
    cmd_add_texenv_passthrough(cmd, &clen, cmd_max_words, GPUREG_TEXENV5_SOURCE);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV_UPDATE_BUFFER, 0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV_BUFFER_COLOR,  0u);

    /* Upload 3-attribute vertex shader (pos, color, texcoord0) */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_CODETRANSFER_CONFIG, 0u);
    cmd_add_burst(cmd, &clen, cmd_max_words, GPUREG_VSH_CODETRANSFER_DATA, VSH_CODE_WORDS, VSH_CODE, 0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_CODETRANSFER_END, 1u);

    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_OPDESCS_CONFIG, 0u);
    cmd_add_burst(cmd, &clen, cmd_max_words, GPUREG_VSH_OPDESCS_DATA, VSH_OPDESCS_WORDS, VSH_OPDESCS, 0u);

    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_ENTRYPOINT, 0x7FFF0000u | VSH_MAIN_OFFSET);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_COM_MODE,   0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_NUM_ATTR,   2u); /* 3 inputs: v0=pos, v1=color, v2=tc0 */
    cmd_add_masked(cmd, &clen, cmd_max_words, 0x0229u, 0xAu, 0x00000000u); /* GEOSTAGE_CONFIG: off */
    cmd_add_reg(cmd, &clen, cmd_max_words, 0x0252u, 0u);                   /* GSH_MISC0 */
    cmd_add_reg(cmd, &clen, cmd_max_words, 0x0254u, 0u);                   /* GSH_MISC1 */
    cmd_add_reg(cmd, &clen, cmd_max_words, 0x0289u, 0x08000100u);          /* GSH_INPUTBUFFER_CONFIG: disable GSH */
    cmd_add_masked(cmd, &clen, cmd_max_words, GPUREG_VSH_INPUTBUFFER_CONFIG, 0xBu, 0xA0000002u);
    cmd_add_reg(cmd, &clen, cmd_max_words, 0x02B0u, 0x7FFF0000u);          /* VSH_BOOLUNIFORM */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_ATTRIBUTES_PERMUTATION_LOW,  0x00000210u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_ATTRIBUTES_PERMUTATION_HIGH, 0x00000000u);

    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_SH_OUTMAP_TOTAL,  3u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_OUTMAP_TOTAL1, 2u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_OUTMAP_TOTAL2, 2u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_OUTMAP_MASK,  0x00000007u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_SH_OUTMAP_O0,     0x03020100u); /* pos: x,y,z,w */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_SH_OUTMAP_O1,     0x0B0A0908u); /* clr: r,g,b,a */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_SH_OUTMAP_O2,     0x1F1F0D0Cu); /* tc0: u,v */
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_SH_OUTATTR_MODE,  0u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_SH_OUTATTR_CLOCK, 0x00000103u);

    for (uint32_t i = 0u; i < VSH_CONST_COUNT; i++) {
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | VSH_CONSTS[i].reg);
        cmd_add_burst(cmd, &clen, cmd_max_words, GPUREG_VSH_FLOATUNIFORM_DATA, 4u, VSH_CONSTS[i].d, 0u);
    }

    /* Bind BifrostTriVertex VBO (stride 24 B: v0=3f, v1=4u8, v2=2f) */
    if (nverts >= 3u && nbatches > 0u) {
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_ATTRIBBUFFERS_LOC,         VRAM_VA_TO_PA(vbo_va) >> 3u);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_ATTRIBBUFFERS_FORMAT_LOW,  0x000007DBu);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_ATTRIBBUFFERS_FORMAT_HIGH, 0x20000000u); /* 3 attributes */
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_ATTRIBBUFFER0_OFFSET,      0u);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_ATTRIBBUFFER0_CONFIG1,     0x00000210u);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_ATTRIBBUFFER0_CONFIG2,     (3u << 28u) | (24u << 16u));

        /* Clear stale TwlBg attribute buffers 1..11 (0x0206..0x0226) */
        for (uint32_t r = 0x0206u; r <= 0x0226u; r++) {
            cmd_add_reg(cmd, &clen, cmd_max_words, r, 0u);
        }

        cmd_add_masked(cmd, &clen, cmd_max_words, GPUREG_PRIMITIVE_CONFIG, 0x1u, 2u); /* 3 outputs - 1 */
        cmd_add_masked(cmd, &clen, cmd_max_words, GPUREG_PRIMITIVE_CONFIG, 0x2u, 0u); /* GPU_TRIANGLES */
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_INDEXBUFFER_CONFIG,  0x80000000u);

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
            if ((b & 63u) == 0u) {
                yield_core0();
            }
            /* Worst-case batch (~66 w) + state restore & FINALIZE tail (~26 w) <= 128 w */
            if (clen + 128u > cmd_max_words) {
                t->cmd_trunc_hits = t->cmd_trunc_hits + 1u;
                break;
            }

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
                cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | VSH_UNIF_PROJ_REG);
                cmd_add_burst(cmd, &clen, cmd_max_words, GPUREG_VSH_FLOATUNIFORM_DATA, 16u, &pica_proj[0][0], 0u);
            }

            uint32_t want_cull = (show_front && show_back) ? 0u : (show_front ? 2u : 1u);
            if (want_cull != cur_cull) {
                cur_cull = want_cull;
                cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FACECULLING_CONFIG, want_cull);
            }

            uint32_t alpha5 = (attr >> GX_POLYATTR_ALPHA_SHIFT) & 0x1Fu;
            uint32_t translucent = (alpha5 >= 1u && alpha5 <= 30u) ? 1u : 0u;
            uint32_t depth_eq = (attr & GX_POLYATTR_DEPTH_EQUAL) ? 1u : 0u;
            uint32_t depth_wr = (translucent && !(attr & GX_POLYATTR_TRANS_DEPTH_WRITE)) ? 0u : 1u;
            uint32_t want_depthmask = (depth_wr ? 0x00001F01u : 0x00000F01u) |
                                      (depth_eq ? 0x20u : 0x70u);
            if (want_depthmask != cur_depthmask) {
                cur_depthmask = want_depthmask;
                cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DEPTH_COLOR_MASK, want_depthmask);
            }

            uint8_t ts = tex_slot[b];
            if (ts < PICA_TEX_CACHE_SLOTS) {
                const BifrostPicaTexSlot *chk = &tc->slots[ts];
                if (!chk->used ||
                    chk->vram_va < 0x1F000000u ||
                    chk->vram_va >= 0x1F600000u ||
                    chk->dim_reg == 0u) {
                    ts = PICA_TEX_SLOT_NONE;
                }
            } else {
                ts = PICA_TEX_SLOT_NONE;
            }
            uint32_t want_tex = (uint32_t)ts;
            uint32_t want_pmode = (ts != PICA_TEX_SLOT_NONE) ? ((attr >> GX_POLYATTR_MODE_SHIFT) & 3u) : 0xFFu;
            if (want_tex != cur_tex_slot || want_pmode != cur_pmode) {
                cur_tex_slot = want_tex;
                cur_pmode = want_pmode;
                if (ts != PICA_TEX_SLOT_NONE) {
                    const BifrostPicaTexSlot *s = &tc->slots[ts];
                    uint32_t tex_regs[5] = {
                        0u,
                        s->dim_reg,
                        s->param_reg,
                        0u,
                        VRAM_VA_TO_PA(s->vram_va) >> 3u
                    };
                    cmd_add_masked(cmd, &clen, cmd_max_words, GPUREG_TEXUNIT_CONFIG, 0xBu, 0x00001001u);
                    cmd_add_masked(cmd, &clen, cmd_max_words, GPUREG_TEXUNIT_CONFIG, 0x4u, 0x00010000u);
                    cmd_add_reg(cmd, &clen, cmd_max_words, 0x008Bu, 0u); /* GPUREG_TEXUNIT0_SHADOW */
                    cmd_add_burst(cmd, &clen, cmd_max_words, GPUREG_TEXUNIT0_BORDER_COLOR, 5u, tex_regs, 1u);
                    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXUNIT0_TYPE, (uint32_t)s->pica_fmt);

                    if (want_pmode == GX_POLYATTR_MODE_DECAL) {
                        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 0u, 0x00000303u);
                        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 1u, 0x00000200u);
                        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 2u, 0x00000004u);
                    } else {
                        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 0u, 0x00030003u);
                        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 1u, 0x00000000u);
                        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 2u, 0x00010001u);
                    }
                } else {
                    cmd_add_masked(cmd, &clen, cmd_max_words, GPUREG_TEXUNIT_CONFIG, 0xBu, 0x00001000u);
                    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 0u, 0x00000000u);
                    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 1u, 0x00000000u);
                    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 2u, 0x00000000u);
                }
            }

            uint32_t want_alphatest = (ts != PICA_TEX_SLOT_NONE) ? 0x00000061u : 0u; /* GREATER 0 */
            if (want_alphatest != cur_alphatest) {
                cur_alphatest = want_alphatest;
                cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FRAGOP_ALPHA_TEST, want_alphatest);
            }

            uint32_t want_colorop = (ts != PICA_TEX_SLOT_NONE || translucent) ? 0x00E40100u : 0x00E40000u;
            if (want_colorop != cur_colorop) {
                cur_colorop = want_colorop;
                cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_COLOR_OPERATION, want_colorop);
            }

            /* Draw batch */
            cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_RESTART_PRIMITIVE,   1u);
            cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_NUMVERTICES,         batch->vert_count);
            cmd_add_reg(cmd, &clen, cmd_max_words, 0x022Au,                    batch->first_vert);
            cmd_add_masked(cmd, &clen, cmd_max_words, 0x0253u,                 0x1u, 1u);
            cmd_add_masked(cmd, &clen, cmd_max_words, GPUREG_START_DRAW_FUNC0, 0x1u, 0u);
            cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DRAWARRAYS,          1u);
            cmd_add_masked(cmd, &clen, cmd_max_words, GPUREG_START_DRAW_FUNC0, 0x1u, 1u);
            cmd_add_masked(cmd, &clen, cmd_max_words, 0x0253u,                 0x1u, 0u);
            cmd_add_reg(cmd, &clen, cmd_max_words, 0x0231u,                    1u);
        }

        /* Restore clean baseline PICA200 state before handing GPU back to TwlBg DMPGL */
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXUNIT_CONFIG,       0x00011000u);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FACECULLING_CONFIG,   0u);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FRAGOP_ALPHA_TEST,    0u);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_COLOR_OPERATION,      0x00E40000u);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_DEPTH_COLOR_MASK,     0x00001F71u);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 0u,  0x00000000u);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 1u,  0x00000000u);
        cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_TEXENV0_SOURCE + 2u,  0x00000000u);
    }

    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FRAMEBUFFER_FLUSH,      1u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FRAMEBUFFER_INVALIDATE, 1u);
    cmd_add_reg(cmd, &clen, cmd_max_words, GPUREG_FINALIZE,               0x12345678u);

    /* Pad command list size to 16-byte multiple (4 words) */
    while ((clen & 3u) != 0u && clen < cmd_max_words) {
        cmd[clen++] = 0u;
    }

    mark_stage_postcode(5u);
    ((twlbg_gx_cmdlist_fn_t)TWLBG_GX_CMDLIST_THUMB)(
        cmd_va, clen * sizeof(uint32_t), 1u, 0u
    );
    uint32_t p3d_spins = wait_gx_bit_clear(GX_BUSY_P3D, 1);
    if (p3d_spins > t->p3d_spins) {
        t->p3d_spins = p3d_spins;
    }
}

/* Stage 6: Fast DisplayTransfer from tiled RGBA8 color_va -> linear Top LCD back buffer. */
static void blit_color_rb_to_screen(uint32_t left_fb, uint32_t format) {
    BifrostStage4Telemetry *t = TELEM;
    if (t->color_va == 0u) {
        return;
    }
    mark_stage_postcode(6u);
    uint32_t dt_flags = ((format & 7u) << 12u); /* IN=RGBA8 */
    ((twlbg_gx_disptrans_fn_t)TWLBG_GX_DISPTRANS_THUMB)(
        t->color_va, PICA_FB_W, PICA_FB_H,
        left_fb, PICA_FB_W, PICA_FB_H,
        dt_flags
    );
    uint32_t ppf_spins = wait_gx_bit_clear(GX_BUSY_PPF, 0);
    if (ppf_spins > t->ppf_spins) {
        t->ppf_spins = ppf_spins;
    }
}

/* Cooperative packet ingestion inside bifrost_post_frame_cb (0x00127324).
 * Slices TEX_DELTA 4 KB chunks and DL_DEF records against t_cb_start so VBlank
 * never runs memcmp/memcpy/compaction and post-frame never overshoots 6.0 ms.
 * Returns true when packet ingestion is complete, false if yielded mid-packet. */
static bool step_ingest_staged_packet(
    BifrostPipeState *ps,
    BifrostStage4Telemetry *t,
    BifrostTexMemory *tex_mem,
    BifrostDlCache *dl_cache,
    uint32_t t_cb_start,
    uint32_t t_ds_anchor,
    uint32_t slice_soft_budget,
    uint32_t slice_dl_guard,
    uint32_t ds_soft_deadline
) {
    const uint8_t *pay = (const uint8_t *)BFR1_DECODE_TEMP_VA;
    const size_t total_len = (size_t)ps->rx_hdr.payload_len;

    uint16_t pinned_dl_id = BIFROST_DL_MAX_SLOTS;
    if (ps->stage == PIPE_STAGE_GXFIFO &&
        ps->gx_cursor.started && !ps->gx_cursor.done &&
        ps->gx_cursor.depth > 0u) {
        uint16_t d1 = ps->gx_cursor.stack[1].dl_id;
        if (d1 < BIFROST_DL_MAX_SLOTS) {
            dl_cache->slots[d1].last_used = ++dl_cache->access_tick;
            pinned_dl_id = d1;
        }
        if (ps->gx_cursor.depth >= 2u) {
            uint16_t d2 = ps->gx_cursor.stack[2].dl_id;
            if (d2 < BIFROST_DL_MAX_SLOTS) {
                dl_cache->slots[d2].last_used = ++dl_cache->access_tick;
                pinned_dl_id = d2;
            }
        }
    }

    if (ps->ingest_sub_type == 0u && ps->ingest_top_off == 0u &&
        ps->rx_hdr.pkt_type != BIFROST_PKT_BUNDLE) {
        ps->ingest_sub_type   = ps->rx_hdr.pkt_type;
        ps->ingest_sub_base   = 0u;
        ps->ingest_sub_len    = total_len;
        ps->ingest_sub_cursor = 0u;
        ps->ingest_top_off    = total_len;
    }

    uint32_t records_this_call = 0u;
    while (ps->ingest_sub_type != 0u || ps->ingest_top_off < total_len) {
        if (ps->ingest_sub_type == 0u) {
            BifrostSubPacketHeader sub;
            const uint8_t *sub_data = NULL;
            if (!bifrost_bundle_next(pay, total_len, &ps->ingest_top_off, &sub, &sub_data)) {
                ps->ingest_top_off = total_len;
                break;
            }
            if (sub.pkt_type == BIFROST_PKT_BUNDLE) {
                continue;
            }
            ps->ingest_sub_type   = sub.pkt_type;
            ps->ingest_sub_base   = (size_t)(sub_data - pay);
            ps->ingest_sub_len    = (size_t)sub.len;
            ps->ingest_sub_cursor = 0u;
        }

        if (ps->ingest_sub_type == BIFROST_PKT_TEX_DELTA) {
            while (ps->ingest_sub_cursor < ps->ingest_sub_len) {
                yield_core0();
                uint32_t now = get_sys_tick32();
                if ((now - t_ds_anchor) >= ds_soft_deadline ||
                    (records_this_call > 0u && (now - t_cb_start) >= slice_soft_budget) ||
                    lgyfb_ready_now()) {
                    return false;
                }
                int rc = bifrost_tex_apply_delta_step(
                    tex_mem,
                    pay + ps->ingest_sub_base,
                    ps->ingest_sub_len,
                    &ps->ingest_sub_cursor
                );
                records_this_call++;
                if (rc <= 0) {
                    ps->ingest_sub_type = 0u;
                    break;
                }
            }
            if (ps->ingest_sub_cursor >= ps->ingest_sub_len) {
                ps->ingest_sub_type = 0u;
            }
        } else if (ps->ingest_sub_type == BIFROST_PKT_DL_DEF) {
            while (ps->ingest_sub_cursor < ps->ingest_sub_len) {
                yield_core0();
                uint32_t now = get_sys_tick32();
                if ((now - t_ds_anchor) >= ds_soft_deadline ||
                    (records_this_call > 0u && (now - t_cb_start) >= slice_dl_guard) ||
                    lgyfb_ready_now()) {
                    return false;
                }
                int rc = bifrost_dl_cache_apply_step(
                    dl_cache,
                    pay + ps->ingest_sub_base,
                    ps->ingest_sub_len,
                    &ps->ingest_sub_cursor,
                    pinned_dl_id
                );
                records_this_call++;
                if (rc <= 0) {
                    ps->ingest_sub_type = 0u;
                    break;
                }
            }
            if (ps->ingest_sub_cursor >= ps->ingest_sub_len) {
                ps->ingest_sub_type = 0u;
            }
        } else if (ps->ingest_sub_type == BIFROST_PKT_GXFIFO) {
            if (ps->ingest_sub_len >= 4u &&
                ps->ingest_sub_len <= BFR1_PAYLOAD_MAX_BYTES &&
                ps->stage != PIPE_STAGE_GXFIFO) {
                memcpy((void *)BFR1_PAYLOAD_SCRATCH_VA,
                       pay + ps->ingest_sub_base,
                       ps->ingest_sub_len);
                t->last_payload_len = (uint32_t)ps->ingest_sub_len;
                ps->ingest_gx_rx = 1u;
            }
            ps->ingest_sub_type = 0u;
        } else {
            ps->ingest_sub_type = 0u;
        }
    }

    ps->ingest_active = 0u;
    t->dl_active_cnt  = dl_cache->active_count;
    if (ps->ingest_gx_rx ||
        ((uint32_t)ps->rx_hdr.flags != ps->ingest_prev_flags && t->last_payload_len >= 4u)) {
        ps->gx_pending = 1u;
    }
    return true;
}

/* Read-only bounded walk of TwlBg_n3ds nn::fnd::ExpHeap free list ('FR' blocks). */
static void probe_expheap_largest_free(uint32_t heap_va, uint32_t *out_va, uint32_t *out_sz) {
    *out_va = 0u;
    *out_sz = 0u;
    if (*(volatile uint32_t *)(heap_va + 0x00u) != 0x45585048u) { /* 'EXPH' */
        return;
    }
    uint32_t heap_start = *(volatile uint32_t *)(heap_va + 0x18u);
    uint32_t heap_end   = *(volatile uint32_t *)(heap_va + 0x1Cu);
    uint32_t blk        = *(volatile uint32_t *)(heap_va + 0x24u);
    for (uint32_t iter = 0u; iter < 16u; iter++) {
        if (blk < heap_start || blk + 16u > heap_end || (blk & 3u) != 0u) {
            break;
        }
        if (*(volatile uint16_t *)(blk + 0u) != 0x4652u) { /* 'FR' */
            break;
        }
        uint32_t sz   = *(volatile uint32_t *)(blk + 4u);
        uint32_t next = *(volatile uint32_t *)(blk + 12u);
        if (sz > *out_sz) {
            *out_va = blk + 16u;
            *out_sz = sz;
        }
        if (next == blk) {
            break;
        }
        blk = next;
    }
}

/* Formally allocate VRAM from TwlBg_n3ds nn::fnd::ExpHeap so HOME menu never collides. */
static uint32_t alloc_vram(uint32_t wrapper_va, uint32_t size) {
    return ((twlbg_expheap_alloc_fn_t)TWLBG_EXPHEAP_ALLOC_THUMB)(
        wrapper_va, size, 0x80u, 0u, 0u, 0u
    );
}

/* Installed at TwlBg_n3ds post-frame callback slot 0x00127324 (invoked by
 * 0x00103EEC @ 0x00111E86 right after nngxSwapBuffers + svcClearEvent, at the
 * start of the 12.20 ms DS active-scanline idle period).
 *
 * Raw LGYFB1 BFR1 Morton unpack stays in bifrost_swap_hook (before svcClearEvent);
 * this callback verifies CRC-16, applies TEX_DELTA / DL_DEF / GXFIFO staging,
 * and runs the 3-stage cooperative time-sliced renderer under a 4.0 ms soft budget. */
/* Shared cooperative time-sliced render worker:
 *   - is_pre_vsync == 1: primary 4.0 ms slice called from bifrost_vsync_hook (0x00103E18)
 *     at t ~= 2.2 ms after DS VBlank (right after LGYFB service + svcClearEvent, BEFORE
 *     3DS LCD VSync wait), guaranteeing every DS frame gets processed regardless of VSync phase.
 *   - is_pre_vsync == 0: opportunistic 2.5 ms bonus slice called from bifrost_post_frame_cb
 *     (0x00127324) AFTER 3DS LCD VSync only when multi-slice work remains and VSync woke early. */
static void bifrost_run_render_slice(int is_pre_vsync) {
    BifrostStage4Telemetry *t = TELEM;
    BifrostPipeState *ps = PIPE_STATE;

    uint32_t bad = 0u;
    if (!t->initialized)         bad |= (1u << 0u);
    if (t->color_va == 0u)       bad |= (1u << 1u);
    if (t->depth_va == 0u)       bad |= (1u << 2u);
    if (t->cmd_va == 0u)         bad |= (1u << 3u);
    if (t->cmd_max_words < 256u) bad |= (1u << 4u);
    if (t->vbo_va == 0u)         bad |= (1u << 5u);
    if (bad != 0u) {
        if (is_pre_vsync) {
            t->probe_last_ticks = 0xE1000000u | bad;
        }
        return;
    }

    bool has_pending_work = ps->rx_staged || ps->ingest_active ||
                            (t->bfr1_hold > 0u && t->last_payload_len >= 4u &&
                             (ps->stage != PIPE_STAGE_IDLE || ps->gx_pending ||
                              !ps->has_rendered_frame || t->last_flags != ps->render_flags));
    if (!is_pre_vsync && !has_pending_work) {
        return;
    }

    ps->cb_calls = ps->cb_calls + 1u;

    uint32_t t_cb_start  = get_sys_tick32();
    uint32_t t_ds_anchor = get_ds_frame_anchor_tick(ps);

    const uint32_t ds_soft_deadline = is_pre_vsync
        ? DS_FRAME_SOFT_DEADLINE_TICKS
        : DS_FRAME_BONUS_SOFT_DEADLINE_TICKS;
    const uint32_t slice_budget = is_pre_vsync
        ? SLICE_SOFT_BUDGET_TICKS
        : SLICE_BONUS_BUDGET_TICKS;
    const uint32_t slice_dl_guard = is_pre_vsync
        ? SLICE_DL_GUARD_TICKS
        : SLICE_BONUS_BUDGET_TICKS;

    bool ds_over = ((t_cb_start - t_ds_anchor) >= ds_soft_deadline);
    bool lgy_rdy = lgyfb_ready_now();
    if (ds_over || lgy_rdy) {
        if (has_pending_work && !ps->pre_vsync_ran) {
            t->late_vsync_skips = t->late_vsync_skips + 1u;
            ps->late_skip_hold  = 120u;
            mark_stage_postcode(ds_over ? 8u : 9u);
        }
        return;
    }

    if (is_pre_vsync) {
        ps->pre_vsync_ran = 1u;
    }

    int did_work = 0;

    BifrostGxState      *gx       = (BifrostGxState *)GX_STATE_VA;
    BifrostTriVertex    *vbo      = (BifrostTriVertex *)t->vbo_va;
    BifrostDrawBatch    *batches  = (BifrostDrawBatch *)BATCH_BUF_VA;
    uint8_t             *tex_slot = (uint8_t *)BATCH_TEX_SLOT_VA;
    BifrostTexMemory    *tex_mem  = (BifrostTexMemory *)TEX_MEM_VA;
    BifrostDlCache      *dl_cache = (BifrostDlCache *)DL_CACHE_VA;
    BifrostPicaTexCache *tc       = (BifrostPicaTexCache *)PICA_TEX_CACHE_VA;

    /* 0. Verify CRC-16 and cooperatively apply any packet unpacked in VBlank */
    if (ps->rx_staged) {
        did_work = 1;
        ps->rx_staged = 0u;
        uint16_t actual_crc = (ps->rx_hdr.payload_len > 0u)
            ? bifrost_crc16_ccitt((const void *)BFR1_DECODE_TEMP_VA, ps->rx_hdr.payload_len)
            : 0u;
        yield_core0();
        if (actual_crc != ps->rx_hdr.payload_crc16) {
            t->bfr1_status = (uint32_t)BIFROST_ERR_CRC_MISMATCH;
            ps->last_st    = (uint32_t)BIFROST_ERR_CRC_MISMATCH;
            if (t->last_payload_len < 4u) {
                t->bfr1_hold = 0u;
            }
            if (t->diag_hold > 0u) {
                t->diag_hold = 120u;
            }
        } else {
            ps->last_ok_hdr       = ps->rx_hdr;
            ps->has_ok_hdr        = 1u;
            t->bfr1_status        = (uint32_t)BIFROST_OK;
            ps->last_st           = (uint32_t)BIFROST_OK;
            ps->ingest_prev_flags = t->last_flags;
            ps->ingest_gx_rx      = 0u;
            ps->ingest_top_off    = 0u;
            ps->ingest_sub_base   = 0u;
            ps->ingest_sub_len    = 0u;
            ps->ingest_sub_cursor = 0u;
            ps->ingest_sub_type   = 0u;
            ps->ingest_active     = 1u;

            t->bfr1_frame_id   = ps->rx_hdr.frame_id;
            t->bfr1_flags_len  = ((uint32_t)ps->rx_hdr.flags << 16u) | (uint32_t)ps->rx_hdr.payload_len;
            t->bfr1_crc_ok_cnt = t->bfr1_crc_ok_cnt + 1u;
            t->last_frame_id   = ps->rx_hdr.frame_id;
            t->last_flags      = (uint32_t)ps->rx_hdr.flags;
            t->last_pkt_type   = (uint32_t)ps->rx_hdr.pkt_type;
            t->bfr1_hold       = BFR1_HOLD_FRAMES;
            ps->holding        = 0u;
        }
    }

    if (ps->ingest_active) {
        did_work = 1;
        if (!step_ingest_staged_packet(
                ps, t, tex_mem, dl_cache, t_cb_start, t_ds_anchor,
                slice_budget, slice_dl_guard, ds_soft_deadline)) {
            mark_stage_postcode(10u);
            t->probe_slice_yields = t->probe_slice_yields + 1u;
            goto done_telemetry;
        }
    }

    if (t->bfr1_hold == 0u || t->last_payload_len < 4u) {
        if (ps->tex_uploading && ps->tex_in_place && ps->tex_upload_slot < PICA_TEX_CACHE_SLOTS) {
            tc->slots[ps->tex_upload_slot].dirty = 1u;
        }
        ps->stage              = PIPE_STAGE_IDLE;
        ps->tex_uploading      = 0u;
        ps->has_rendered_frame = 0u;
        if (did_work) {
            goto done_telemetry;
        }
        t->probe_last_ticks = 0xE2000000u |
                              ((ps->cb_calls & 0xFu) << 20u) |
                              ((t->bfr1_hold & 0xFu) << 16u) |
                              (t->last_payload_len & 0xFFFFu);
        if (t->probe_worker_runs == 0u) {
            t->probe_slice_yields = ps->cb_calls;
        }
        return;
    }
    if (t->probe_worker_runs == 0u && ps->stage == PIPE_STAGE_IDLE) {
        t->probe_slice_yields = 0u;
    }

    /* 1..3. Cooperative time-sliced render pipeline */
    {
        if (ps->stage == PIPE_STAGE_IDLE) {
            uint16_t want_flags = (uint16_t)t->last_flags;
            if (ps->gx_pending || !ps->has_rendered_frame || (uint32_t)want_flags != ps->render_flags) {
                ps->gx_pending         = 0u;
                ps->render_flags       = (uint32_t)want_flags;
                ps->render_payload_len = t->last_payload_len;
                uint32_t diag_en = (want_flags & BIFROST_FLAG_DIAG_GATE_EN) ? 1u : 0u;
                uint32_t gate    = diag_en ? (((uint32_t)want_flags >> BIFROST_FLAG_DIAG_GATE_SHIFT) & 3u) : 3u;
                if (gate != t->active_gate) {
                    t->active_gate    = gate;
                    t->psc_spins      = 0u;
                    t->p3d_spins      = 0u;
                    t->ppf_spins      = 0u;
                    t->timeout_hits   = 0u;
                    t->cmd_trunc_hits = 0u;
                }
                ps->render_gate = gate;
                if (gate == 0u) {
                    ps->nverts     = 0u;
                    ps->nbatches   = 0u;
                    t->tri_count   = 0u;
                    t->batch_count = 0u;
                    ps->stage      = PIPE_STAGE_DRAW;
                } else {
                    bifrost_gx_reset_frame(gx);
                    memset(&ps->gx_cursor, 0, sizeof(ps->gx_cursor));
                    ps->stage = PIPE_STAGE_GXFIFO;
                }
            }
        }

        if (ps->stage == PIPE_STAGE_GXFIFO) {
            uint32_t now = get_sys_tick32();
            bool gx_cb_over = ((now - t_cb_start) >= slice_budget);
            if (gx_cb_over ||
                (now - t_ds_anchor) >= ds_soft_deadline ||
                lgyfb_ready_now()) {
                if (gx_cb_over || !ps->pre_vsync_ran) {
                    mark_stage_postcode(gx_cb_over ? 4u : 8u);
                }
                t->probe_slice_yields = t->probe_slice_yields + 1u;
                goto done_telemetry;
            }
            did_work = 1;
            mark_stage_postcode(1u);
            BifrostYieldCtx yc = {
                t_cb_start,
                slice_budget,
                t_ds_anchor,
                ds_soft_deadline
            };
            bool done = bifrost_gx_execute_batched_cached_sliced(
                gx, (const uint32_t *)BFR1_PAYLOAD_SCRATCH_VA, ps->render_payload_len >> 2u,
                dl_cache, vbo, t->vbo_max_verts, batches, MAX_BATCHES,
                &ps->gx_cursor, pipe_should_yield, &yc
            );
            if (!done) {
                t->probe_slice_yields = t->probe_slice_yields + 1u;
                goto done_telemetry;
            }
            ps->nverts       = ps->gx_cursor.out_count;
            ps->nbatches     = ps->gx_cursor.batch_count;
            t->tri_count     = (uint32_t)(ps->nverts / 3u);
            t->batch_count   = (uint32_t)ps->nbatches;
            t->dl_active_cnt = dl_cache->active_count;
            if (ps->nverts > 0u) {
                ((twlbg_flush_dcache_fn_t)TWLBG_FLUSH_DCACHE_THUMB)(
                    t->vbo_va, (uint32_t)(ps->nverts * sizeof(BifrostTriVertex))
                );
            }
            ps->tex_idx       = 0u;
            ps->tex_pass      = 0u;
            ps->tex_uploading = 0u;
            tc->frame_tick++;
            if ((tex_mem->tex_dirty_blocks[0] | tex_mem->tex_dirty_blocks[1] |
                 tex_mem->tex_dirty_blocks[2] | tex_mem->tex_dirty_blocks[3] |
                 tex_mem->pltt_dirty_blocks[0]) != 0u) {
                for (uint32_t i = 0u; i < PICA_TEX_CACHE_SLOTS; i++) {
                    BifrostPicaTexSlot *s = &tc->slots[i];
                    if (s->used && !s->dirty &&
                        bifrost_tex_overlaps_dirty(tex_mem, s->teximage_param, s->pltt_base)) {
                        s->dirty = 1u;
                    }
                }
                bifrost_tex_clear_dirty(tex_mem);
            }
            ps->stage         = PIPE_STAGE_TEX;
        }

        if (ps->stage == PIPE_STAGE_TEX) {
            did_work = 1;
            if (ps->render_gate == 2u) {
                for (size_t b = 0u; b < ps->nbatches; b++) {
                    tex_slot[b] = PICA_TEX_SLOT_NONE;
                }
                ps->tex_uploading = 0u;
                ps->stage = PIPE_STAGE_DRAW;
            } else {
                mark_stage_postcode(2u);
                while (ps->tex_idx < ps->nbatches) {
                    size_t b = ps->tex_idx;
                    if (!ps->tex_uploading) {
                        if ((b & 63u) == 0u) {
                            yield_core0();
                        }
                        uint32_t now = get_sys_tick32();
                        if ((now - t_cb_start) >= slice_budget ||
                            (now - t_ds_anchor) >= ds_soft_deadline ||
                            lgyfb_ready_now()) {
                            t->probe_slice_yields = t->probe_slice_yields + 1u;
                            goto done_telemetry;
                        }
                        uint32_t attr = batches[b].polygon_attr;
                        uint32_t alpha5 = (attr >> GX_POLYATTR_ALPHA_SHIFT) & 0x1Fu;
                        uint32_t fmt = (batches[b].teximage_param >> 26u) & 7u;
                        if (fmt == BIFROST_TEX_FMT_NONE || alpha5 == 0u || batches[b].vert_count < 3u) {
                            tex_slot[b] = PICA_TEX_SLOT_NONE;
                            ps->tex_idx = b + 1u;
                            continue;
                        }
                        int allow_reset = (ps->tex_pass == 0u);
                        uint8_t slot = begin_or_lookup_pica_tex(
                            ps, tc, batches[b].teximage_param,
                            batches[b].pltt_base, allow_reset
                        );
                        if (slot == PICA_TEX_SLOT_NEED_RESET) {
                            memset(tc->slots, 0, sizeof(tc->slots));
                            tc->pool_used      = 0u;
                            tc->pool2_used     = 0u;
                            tc->active_count   = 0u;
                            tc->next_evict     = 0u;
                            t->tex_pool_resets = t->tex_pool_resets + 1u;
                            ps->tex_pass       = 1u;
                            ps->tex_idx        = 0u;
                            ps->tex_uploading  = 0u;
                            continue;
                        }
                        if (!ps->tex_uploading) {
                            tex_slot[b] = (slot < PICA_TEX_CACHE_SLOTS) ? slot : PICA_TEX_SLOT_NONE;
                            ps->tex_idx = b + 1u;
                            continue;
                        }
                    }

                    /* Cooperative 8-row-band decode + PICA Morton swizzle in 16 KB AXI WRAM */
                    bool band_failed = false;
                    while (ps->tex_y0 < ps->tex_h) {
                        yield_core0();
                        uint32_t now = get_sys_tick32();
                        if ((now - t_cb_start) >= slice_budget ||
                            (now - t_ds_anchor) >= ds_soft_deadline ||
                            lgyfb_ready_now()) {
                            t->probe_slice_yields = t->probe_slice_yields + 1u;
                            goto done_telemetry;
                        }
                        if (!bifrost_tex_decode_rgba8_rows(
                                tex_mem, ps->tex_param, ps->tex_pltt,
                                ps->tex_y0, 8u,
                                (uint8_t *)TEX_BAND_SCRATCH_VA, TEX_BAND_SCRATCH_BYTES)) {
                            band_failed = true;
                            break;
                        }
                        uint32_t ty = ((uint32_t)ps->tex_h - 8u - (uint32_t)ps->tex_y0) >> 3u;
                        uint16_t *band_dst = ((uint16_t *)ps->tex_va) + ty * ((uint32_t)ps->tex_w * 8u);
                        if (!bifrost_tex_swizzle_pica16(
                                (const uint8_t *)TEX_BAND_SCRATCH_VA,
                                ps->tex_w, 8u,
                                ps->tex_use_rgba4 != 0u,
                                band_dst)) {
                            band_failed = true;
                            break;
                        }
                        ps->tex_y0 = (uint16_t)(ps->tex_y0 + 8u);
                    }

                    ps->tex_uploading = 0u;
                    if (band_failed) {
                        if (ps->tex_in_place && ps->tex_upload_slot < PICA_TEX_CACHE_SLOTS) {
                            tc->slots[ps->tex_upload_slot].dirty = 1u;
                        }
                        tex_slot[b] = PICA_TEX_SLOT_NONE;
                        ps->tex_idx = b + 1u;
                        continue;
                    }

                    ((twlbg_flush_dcache_fn_t)TWLBG_FLUSH_DCACHE_THUMB)(ps->tex_va, ps->tex_bytes);
                    if (!ps->tex_in_place) {
                        if (ps->tex_use_pool2) {
                            tc->pool2_used += ps->tex_bytes;
                        } else {
                            tc->pool_used += ps->tex_bytes;
                        }
                        tc->active_count++;
                    }
                    BifrostTexInfo finfo;
                    bifrost_tex_parse_param(ps->tex_param, &finfo);
                    BifrostPicaTexSlot *dst = &tc->slots[ps->tex_upload_slot];
                    dst->teximage_param = ps->tex_param;
                    dst->pltt_base      = ps->tex_pltt;
                    dst->vram_va        = ps->tex_va;
                    dst->alloc_bytes    = ps->tex_alloc_bytes;
                    dst->dim_reg        = ((uint32_t)ps->tex_w << 16u) | (uint32_t)ps->tex_h;
                    dst->param_reg      = (pica_wrap_mode(finfo.repeat_s, finfo.flip_s) << 12u) |
                                          (pica_wrap_mode(finfo.repeat_t, finfo.flip_t) << 8u);
                    dst->last_used_tick = tc->frame_tick;
                    dst->pica_fmt       = ps->tex_use_rgba4 ? 4u : 2u;
                    dst->used           = 1u;
                    dst->dirty          = 0u;

                    tex_slot[b] = ps->tex_upload_slot;
                    ps->tex_idx = b + 1u;
                }
                t->tex_cache_cnt = tc->active_count;
                ps->stage = PIPE_STAGE_DRAW;
            }
        }

        if (ps->stage == PIPE_STAGE_DRAW) {
            uint32_t draw_guard = (ps->nverts > 1024u)
                ? SLICE_DRAW_HEAVY_GUARD_TICKS
                : SLICE_DRAW_LIGHT_GUARD_TICKS;
            if (!is_pre_vsync && draw_guard > SLICE_BONUS_BUDGET_TICKS) {
                draw_guard = SLICE_BONUS_BUDGET_TICKS;
            }
            uint32_t draw_ds_deadline = is_pre_vsync
                ? ((ps->nverts > 1024u)
                    ? DS_FRAME_DRAW_HEAVY_DEADLINE_TICKS
                    : DS_FRAME_DRAW_LIGHT_DEADLINE_TICKS)
                : DS_FRAME_BONUS_DRAW_DEADLINE_TICKS;
            uint32_t now = get_sys_tick32();
            bool draw_ds_late = ((now - t_ds_anchor) >= draw_ds_deadline) ||
                                lgyfb_ready_now();
            if (draw_ds_late || (now - t_cb_start) >= draw_guard) {
                if (draw_ds_late) {
                    if (is_pre_vsync) {
                        t->late_vsync_skips = t->late_vsync_skips + 1u;
                        ps->late_skip_hold  = 120u;
                        mark_stage_postcode(3u);
                    }
                } else {
                    mark_stage_postcode(4u);
                }
                t->probe_slice_yields = t->probe_slice_yields + 1u;
                goto done_telemetry;
            }
            did_work = 1;
            pica_draw_to_color_rb(
                (uint16_t)ps->render_flags, ps->render_gate, ps->nverts, ps->nbatches
            );
            ps->has_rendered_frame = 1u;
            ps->stage = PIPE_STAGE_IDLE;
            t->probe_worker_runs = t->probe_worker_runs + 1u;
            mark_stage_postcode(7u);
        }
    }

done_telemetry:
    if (did_work || is_pre_vsync) {
        uint32_t t_cb_end = get_sys_tick32();
        uint32_t cb_ticks = t_cb_end - t_cb_start;
        t->probe_last_ticks = cb_ticks;
        if (cb_ticks > t->probe_peak_ticks) {
            t->probe_peak_ticks = cb_ticks;
        }
        if (cb_ticks > CB_BUDGET_WARN_TICKS) {
            ps->cb_over_sticky = 1u;
        }
        if (did_work) {
            uint32_t span_ticks = t_cb_end - t_ds_anchor;
            if (span_ticks > t->span_peak_ticks) {
                t->span_peak_ticks = span_ticks;
            }
        }
    }
}

static void bifrost_post_frame_cb(void) {
    BifrostPipeState *ps = PIPE_STATE;
    uint32_t self_va = (uint32_t)(uintptr_t)&bifrost_post_frame_cb;
    if (ps->orig_post_cb != 0u && ps->orig_post_cb != self_va) {
        ((twlbg_post_cb_fn_t)ps->orig_post_cb)();
    }
    bifrost_run_render_slice(0);
}

/* 16-byte ARM32 Dual-Entry Vector Table at 0x0012F000 (.text.entry):
 *   0x0012F000 : Thumb BLX target from 0x00106090 (nngxSwapBuffers) -> bifrost_swap_hook
 *   0x0012F004 : Thumb BLX target from 0x00103E18 (nngxWaitVSync)   -> bifrost_vsync_hook
 * Preserves r0..r3, r12, sp, lr untouched and interworks cleanly to Thumb (+1 bit). */
__asm__(
    ".section .text.entry, \"ax\", %progbits\n"
    ".arm\n"
    ".align 2\n"
    ".global bifrost_entry_vectors\n"
    "bifrost_entry_vectors:\n"
    "    ldr pc, 1f\n"
    "    ldr pc, 2f\n"
    "1:  .word bifrost_swap_hook\n"
    "2:  .word bifrost_vsync_hook\n"
    ".thumb\n"
);

/* Hooked at TwlBg_n3ds inner 0x00103E18 (replacing `bl 0x00106480` nngxWaitVSync),
 * right after 0x001054DC (LGYFB VBlank service) and 0x00103DF2 (svcClearEvent). */
void bifrost_vsync_hook(uint32_t wait_mode) {
    volatile uint32_t *p_cnt0 = (volatile uint32_t *)TWLBG_PDC_VSYNC_CNT0_VA;
    volatile uint32_t *p_cnt1 = (volatile uint32_t *)TWLBG_PDC_VSYNC_CNT1_VA;
    uint32_t snap0 = *p_cnt0;
    uint32_t snap1 = *p_cnt1;

    yield_core0();
    bifrost_run_render_slice(1);

    uint32_t sel = wait_mode - 0x0400u;
    for (;;) {
        if (sel == 0u) {
            if (*p_cnt0 != snap0) break;
        } else if (sel == 1u) {
            if (*p_cnt1 != snap1) break;
        } else if (sel == 2u) {
            if (*p_cnt0 != snap0 && *p_cnt1 != snap1) break;
        } else {
            break;
        }
        yield_core0();
    }
}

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
        BifrostPipeState *ps = PIPE_STATE;
        if (!t->initialized) {
            bifrost_gx_init((BifrostGxState *)GX_STATE_VA);
            bifrost_tex_mem_init((BifrostTexMemory *)TEX_MEM_VA);
            bifrost_dl_cache_init((BifrostDlCache *)DL_CACHE_VA);
            BifrostPicaTexCache *tc = (BifrostPicaTexCache *)PICA_TEX_CACHE_VA;
            memset(tc, 0, sizeof(BifrostPicaTexCache));

            /* Allocate Color RB (RGBA8), Depth RB (D24S8), and Command List (64 KB pref, 32 KB fallback) from Bank A ExpHeap */
            uint32_t color_va = alloc_vram(TWLBG_BANK_A_WRAPPER_VA, PICA_RB_SIZE);
            uint32_t depth_va = alloc_vram(TWLBG_BANK_A_WRAPPER_VA, PICA_RB_SIZE);
            uint32_t cmd_va   = alloc_vram(TWLBG_BANK_A_WRAPPER_VA, PICA_CMD_PREF_WORDS * sizeof(uint32_t));
            uint32_t cmd_max_words = 0u;
            if (cmd_va != 0u) {
                cmd_max_words = PICA_CMD_PREF_WORDS;
            } else {
                cmd_va = alloc_vram(TWLBG_BANK_A_WRAPPER_VA, PICA_CMD_MIN_WORDS * sizeof(uint32_t));
                if (cmd_va != 0u) {
                    cmd_max_words = PICA_CMD_MIN_WORDS;
                }
            }

            /* Allocate primary Texture Pool A from Bank A (steps down gracefully) */
            static const uint32_t k_tex_sizes_a[4] = {
                PICA_TEX_PREF_BYTES, 0x00030000u, 0x00020000u, 0x00010000u
            };
            uint32_t pool_base = 0u, pool_size = 0u;
            for (uint32_t i = 0u; i < 4u; i++) {
                pool_base = alloc_vram(TWLBG_BANK_A_WRAPPER_VA, k_tex_sizes_a[i]);
                if (pool_base != 0u) {
                    pool_size = k_tex_sizes_a[i];
                    break;
                }
            }

            /* Allocate VBO formally from Bank B ExpHeap first (384 KB = 16,384 verts = 5,461 tris) */
            static const uint32_t k_vbo_sizes_b[3] = {
                PICA_VBO_PREF_BYTES, 0x00050000u, 0x00040000u
            };
            uint32_t vbo_va = 0u, vbo_bytes = 0u;
            for (uint32_t i = 0u; i < 3u; i++) {
                vbo_va = alloc_vram(TWLBG_BANK_B_WRAPPER_VA, k_vbo_sizes_b[i]);
                if (vbo_va != 0u) {
                    vbo_bytes = k_vbo_sizes_b[i];
                    break;
                }
            }

            /* Allocate spill Texture Pool B from Bank B (240 + 320 = 560 KB; leaves ~149.5 KB free for HOME) */
            static const uint32_t k_tex_sizes_b[6] = {
                PICA_TEX2_PREF_BYTES, 0x00048000u, 0x00040000u,
                0x00030000u, 0x00020000u, 0x00010000u
            };
            uint32_t pool2_base = 0u, pool2_size = 0u;
            for (uint32_t i = 0u; i < 6u; i++) {
                pool2_base = alloc_vram(TWLBG_BANK_B_WRAPPER_VA, k_tex_sizes_b[i]);
                if (pool2_base != 0u) {
                    pool2_size = k_tex_sizes_b[i];
                    break;
                }
            }

            /* Probe REMAINING ExpHeap free space after our formal allocations */
            uint32_t free_a_va = 0u, free_a_sz = 0u;
            uint32_t free_b_va = 0u, free_b_sz = 0u;
            probe_expheap_largest_free(TWLBG_BANK_A_EXPHEAP_VA, &free_a_va, &free_a_sz);
            probe_expheap_largest_free(TWLBG_BANK_B_EXPHEAP_VA, &free_b_va, &free_b_sz);
            t->bank_a_free_va = free_a_va;
            t->bank_a_free_sz = free_a_sz;
            t->bank_b_free_va = free_b_va;
            t->bank_b_free_sz = free_b_sz;

            t->color_va        = color_va;
            t->depth_va        = depth_va;
            t->cmd_va          = cmd_va;
            t->cmd_max_words   = cmd_max_words;
            t->cmd_trunc_hits  = 0u;
            t->tex_pool_resets = 0u;
            t->vbo_va          = vbo_va;
            t->vbo_max_verts = vbo_bytes / (uint32_t)sizeof(BifrostTriVertex);
            tc->pool_base    = pool_base;
            tc->pool_size    = pool_size;
            tc->pool_used    = 0u;
            tc->pool2_base   = pool2_base;
            tc->pool2_size   = pool2_size;
            tc->pool2_used   = 0u;
            t->tex_pool_va   = pool_base;
            t->tex_pool_size = pool_size + pool2_size;
            t->stage_marker  = 0u;
            t->active_gate   = 0xFFu;
            t->diag_hold     = 0u;
            t->prev_left_fb  = 0u;
            t->timeout_hits  = 0u;

            /* One-time clock probe: measure 1M-iter loop */
            uint32_t lt0 = get_sys_tick32();
            volatile uint32_t spin_cnt = 1000000u;
            while (spin_cnt > 0u) {
                spin_cnt = spin_cnt - 1u;
            }
            t->probe_loop_ticks   = get_sys_tick32() - lt0;
            t->probe_peak_ticks   = 0u;
            t->probe_slice_yields = 0u;
            t->probe_last_ticks   = 0u;
            t->probe_worker_runs  = 0u;
            t->swap_peak_ticks    = 0u;
            t->swap_last_ticks    = 0u;
            t->span_peak_ticks    = 0u;
            t->late_vsync_skips   = 0u;

            memset(ps, 0, sizeof(BifrostPipeState));
            ps->last_st = (uint32_t)BIFROST_ERR_NO_SYNC;

            /* Install post-frame callback in TwlBg_n3ds slot 0x00127324 */
            uint32_t self_cb = (uint32_t)(uintptr_t)&bifrost_post_frame_cb;
            uint32_t prev_cb = *(volatile uint32_t *)TWLBG_POST_FRAME_CB_PTR;
            ps->orig_post_cb = (prev_cb != self_cb) ? prev_cb : 0u;
            *(volatile uint32_t *)TWLBG_POST_FRAME_CB_PTR = self_cb;

            t->initialized   = 1u;
        }

        uint32_t t_swap_start = get_sys_tick32();
        ps->last_swap_start_tick = t_swap_start;
        ps->pre_vsync_ran        = 0u;

        if (ps->late_skip_hold > 0u) {
            ps->late_skip_hold = ps->late_skip_hold - 1u;
        }

        /* Re-install post-frame callback if TwlBg ever overwrote slot 0x00127324
         * (e.g. back to stock 0x00101095 bx lr installed by 0x001001D2). */
        uint32_t self_cb = (uint32_t)(uintptr_t)&bifrost_post_frame_cb;
        uint32_t cur_cb  = *(volatile uint32_t *)TWLBG_POST_FRAME_CB_PTR;
        if (cur_cb != self_cb) {
            if (cur_cb != 0u) {
                ps->orig_post_cb = cur_cb;
            }
            *(volatile uint32_t *)TWLBG_POST_FRAME_CB_PTR = self_cb;
        }

        t->swap_frames = t->swap_frames + 1u;
        t->top_fb_va   = left_fb;
        t->top_stride  = stride;
        t->top_format  = format;

        /* Fast VBlank path (<= 2.5 ms budget):
         *   1) Peek 8 KB header band and short-circuit held duplicate frames immediately.
         *   2) For new frames, unpack raw payload bytes into BFR1_DECODE_TEMP_VA
         *      (deferring CRC-16, TEX_DELTA, DL_DEF & compaction to bifrost_post_frame_cb).
         *   3) DisplayTransfer completed color_va -> left_fb + 1-flush LEDs. */
        uint32_t lgy_va = *(volatile uint32_t *)LGYFB1_ACTIVE_VA_PTR;
        if (lgy_va < 0x1F300000u || lgy_va >= 0x1F600000u) {
            lgy_va = LGYFB1_FALLBACK_VA;
        }
        t->last_lgy_va = lgy_va;

        ((twlbg_flush_dcache_fn_t)TWLBG_INVALIDATE_DCACHE_THUMB)(lgy_va, 0x2000u);

        BifrostPacketHeader hdr;
        BifrostStatus st = bifrost_peek_morton_rgba8_header((const uint32_t *)lgy_va, &hdr);
        int known_pkt = (st == BIFROST_OK) &&
                        (hdr.pkt_type == BIFROST_PKT_GXFIFO ||
                         hdr.pkt_type == BIFROST_PKT_TEX_DELTA ||
                         hdr.pkt_type == BIFROST_PKT_DL_DEF ||
                         hdr.pkt_type == BIFROST_PKT_BUNDLE);

        if (known_pkt) {
            int is_dup = (ps->has_ok_hdr &&
                          hdr.frame_id      == ps->last_ok_hdr.frame_id &&
                          hdr.pkt_type      == ps->last_ok_hdr.pkt_type &&
                          hdr.flags         == ps->last_ok_hdr.flags &&
                          hdr.payload_len   == ps->last_ok_hdr.payload_len &&
                          hdr.payload_crc16 == ps->last_ok_hdr.payload_crc16);
            if (is_dup) {
                t->bfr1_status = (uint32_t)BIFROST_OK;
                ps->last_st    = (uint32_t)BIFROST_OK;
                t->bfr1_hold   = BFR1_HOLD_FRAMES;
                ps->holding    = 0u;
            } else if (!ps->rx_staged && !ps->ingest_active) {
                uint32_t total_px = BIFROST_SYNC_PIXELS + (((16u + (uint32_t)hdr.payload_len) * 8u + 14u) / 15u);
                uint32_t rows     = (total_px + 255u) >> 8u;
                uint32_t bands    = (rows + 7u) >> 3u;
                uint32_t inv_sz   = bands * 0x2000u;
                if (inv_sz > 0x30000u) {
                    inv_sz = 0x30000u;
                }
                if (inv_sz > 0x2000u) {
                    ((twlbg_flush_dcache_fn_t)TWLBG_INVALIDATE_DCACHE_THUMB)(
                        lgy_va + 0x2000u, inv_sz - 0x2000u
                    );
                }
                st = bifrost_unpack_morton_rgba8_payload(
                    (const uint32_t *)lgy_va,
                    &hdr,
                    (void *)BFR1_DECODE_TEMP_VA,
                    BFR1_PAYLOAD_MAX_BYTES
                );
                if (st == BIFROST_OK) {
                    ps->rx_hdr   = hdr;
                    ps->rx_staged = 1u;
                    t->bfr1_hold = BFR1_HOLD_FRAMES;
                    ps->holding  = 0u;
                } else {
                    t->bfr1_status = (uint32_t)st;
                    ps->last_st    = (uint32_t)st;
                }
            } else {
                /* Staging buffer still finishing a multi-slice burst; keep hold alive */
                t->bfr1_hold = BFR1_HOLD_FRAMES;
                ps->holding  = 0u;
            }

            if (st == BIFROST_OK) {
                if (hdr.flags & BIFROST_FLAG_DIAG_GATE_EN) {
                    t->diag_hold = 120u;
                }
            }
        } else {
            t->bfr1_status = (uint32_t)st;
            ps->last_st    = (uint32_t)st;
            if (t->bfr1_hold > 0u && t->last_payload_len >= 4u) {
                t->bfr1_hold = t->bfr1_hold - 1u;
                ps->holding  = 1u;
            } else {
                ps->holding  = 0u;
            }
            /* Keep diagnostic LED bar permanently visible once enabled in debug builds */
        }

        if (ps->has_rendered_frame && t->bfr1_hold > 0u) {
            blit_color_rb_to_screen(left_fb, format);
        }

        {
            uint32_t swap_ticks = get_sys_tick32() - t_swap_start;
            t->swap_last_ticks = swap_ticks;
            if (swap_ticks > t->swap_peak_ticks) {
                t->swap_peak_ticks = swap_ticks;
            }
            if (swap_ticks > SWAP_BUDGET_WARN_TICKS) {
                ps->swap_over_sticky = 1u;
            }
        }

        draw_diag_hud_leds(left_fb, stride, format, (int32_t)ps->last_st, ps->holding);
        t->prev_left_fb = left_fb;
    }

    ((twlbg_swap_fn_t)TWLBG_ORIG_SWAP_FN_THUMB)(
        screen, buf_idx, left_fb, right_fb, stride, format, active_idx
    );
}
