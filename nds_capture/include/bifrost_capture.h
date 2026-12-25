#ifndef BIFROST_CAPTURE_H
#define BIFROST_CAPTURE_H

#include <stdint.h>
#include <stddef.h>
#include "bifrost_protocol.h"
#include "bifrost_texture.h"
#include "bifrost_dl_cache.h"
#include "bifrost_gxfifo.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Fixed Extended RAM Layout (0x02400000..0x025C2000, 16 MB TWL / ExtRAM)
 * =========================================================================
 * Clear of DS 4 MB Main RAM (0x02000000..0x023FFFFF), nds-bootstrap v2.4.2
 * cardengine/tables (0x02680000..0x027FFFFF), AND DSi-mode ROM cache
 * (0x0C800000 / 0x02800000+)! Leaves ~760 KB headroom below 0x02680000
 * while staying within ARM BL +/-32 MB range from Main RAM and ITCM.
 */
#define BIFROST_CAP_CODE_BASE        0x02400000u /* 16 KB flat runtime binary   */
#define BIFROST_CAP_CONFIG_ADDR      0x02400040u /* 64 B BifrostCapConfig       */
#define BIFROST_CAP_TRAMP_BASE       0x02404000u /* 48 KB patcher trampolines   */
#define BIFROST_CAP_STATE_BASE       0x02410000u /* ~1.70 MB BifrostCapState    */

#define BIFROST_CAP_CONFIG_MAGIC     0x43524642u /* ASCII 'BFRC'                */
#define BIFROST_CAP_CFG_FLAG_WIDE    (1u << 0u)  /* 1 = 15:9, 0 = 4:3           */
#define BIFROST_CAP_CFG_FLAG_DIAG    (1u << 1u)  /* 1 = enable Top-Screen LEDs  */

#define BIFROST_CAP_MAX_GX_WORDS     16000u      /* 64,000 B <= uint16_t 65535  */
#define BIFROST_CAP_BUNDLE_CAP       65536u
#define BIFROST_CAP_DL_STAGE_BYTES   (384u * 1024u) /* Staging snapshot for PENDING DLs */

#define BIFROST_CAP_DL_FREE          0u
#define BIFROST_CAP_DL_PENDING       1u
#define BIFROST_CAP_DL_SYNCED        2u

/* Patcher-populated configuration block at 0x02400040 (64 bytes exact) */
typedef struct {
    uint32_t orig_g3d_send_dl;
    uint32_t orig_g3d_buffer_op_n;
    uint32_t orig_mi_cpu_send32;
    uint32_t orig_gx_load_tex;
    uint32_t orig_gx_load_tex_pltt;
    uint32_t orig_gx_end_load_tex;
    uint32_t flags;
    uint32_t magic;
    uint32_t reserved[8];
} BifrostCapConfig;

typedef struct {
    uint32_t src_addr;
    uint32_t byte_len;
    uint32_t hash;
    uint32_t last_used_frame;
    uint32_t stage_off;
    uint32_t tx_offset;
    uint8_t  state;
    uint8_t  pad[3];
} BifrostCapDlEntry;

typedef struct {
    uint8_t  tex_live[BIFROST_TEX_VRAM_SIZE];      /* 512 KB */
    uint8_t  tex_shadow[BIFROST_TEX_VRAM_SIZE];    /* 512 KB */
    uint8_t  pltt_live[BIFROST_PLTT_VRAM_SIZE];    /*  96 KB */
    uint8_t  pltt_shadow[BIFROST_PLTT_VRAM_SIZE];  /*  96 KB */
    uint32_t gx_words[BIFROST_CAP_MAX_GX_WORDS];   /*  64 KB */
    uint8_t  bundle_buf[BIFROST_CAP_BUNDLE_CAP];   /*  64 KB */
    uint8_t  dl_stage_buf[BIFROST_CAP_DL_STAGE_BYTES]; /* 384 KB */
    uint16_t vram_stage[BIFROST_VRAM_PIXELS];          /*  96 KB cached VRAM_A staging */

    BifrostCapDlEntry dl_slots[BIFROST_DL_MAX_SLOTS];
    uint32_t          dl_stage_used;
    uint32_t          dl_trickle_cursor;
    uint32_t          pltt_trickle_cursor;
    uint32_t          tex_trickle_cursor;
    uint32_t          last_tx_rows;
    uint32_t          saved_master_bright_a;

    BifrostGxWriter gxw;

    /* Inline register port (0x04000440..0x0400057C) multi-word accumulator */
    uint32_t port_cmd;
    uint32_t port_need;
    uint32_t port_have;
    uint32_t port_args[32];

    /* Raw 0x04000400 tracking so BEGIN_VTXS sets has_geometry */
    uint32_t raw_pack_pending;

    /* Runtime flags & saved display state */
    uint32_t frame_id;
    uint32_t in_hook;
    uint32_t has_geometry;
    uint32_t streaming_active;
    uint32_t tex_dirty_mask[4];  /* 128 bits for 512 KB / 4 KB Texture VRAM */
    uint32_t pltt_dirty_mask;    /* 24 bits for 96 KB / 4 KB Palette VRAM   */
    uint32_t saved_dispcnt_a;
    uint32_t saved_vramcnt_a;

    /* Diagnostic telemetry counters (inspectable via debugger) */
    uint32_t dbg_swaps;
    uint32_t dbg_packets_sent;
    uint32_t dbg_gx_overflows;
    uint32_t dbg_last_gx_bytes;
    uint32_t dbg_last_bundle_bytes;
    uint32_t dbg_last_tex_bytes;
    uint32_t dbg_dl_calls;
    uint32_t dbg_dl_hits;
    uint32_t dbg_dl_misses;
    uint32_t dbg_dl_bytes_sent;
    uint32_t dbg_tex_loads;
    uint32_t dbg_pltt_loads;
} BifrostCapState;

#define BIFROST_CAP_STATE ((BifrostCapState *)BIFROST_CAP_STATE_BASE)
#define BIFROST_CAP_CFG   ((const BifrostCapConfig *)BIFROST_CAP_CONFIG_ADDR)

void bifrost_cap_init(void);
void bifrost_hook_g3d_send_dl(const void *src, uint32_t sz);
void bifrost_hook_g3d_buffer_op_n(uint32_t op, const uint32_t *args, uint32_t num);
void bifrost_hook_mi_cpu_send32(const void *src, volatile void *dst, uint32_t sz);
void bifrost_hook_gx_load_tex(const void *src, uint32_t dst_slot_addr, uint32_t sz);
void bifrost_hook_gx_load_tex_pltt(const void *src, uint32_t dst_slot_addr, uint32_t sz);
void bifrost_hook_gx_end_load_tex(void);
void bifrost_hook_port_write(uint32_t reg_addr, uint32_t val);
void bifrost_hook_g3_mtx_helper(const uint32_t *mtx, uint32_t cmd, uint32_t word_cnt);
void bifrost_cap_on_swap_buffers(uint32_t swap_flags);

#ifdef __cplusplus
}
#endif

#endif /* BIFROST_CAPTURE_H */
