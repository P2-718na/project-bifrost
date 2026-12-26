#ifndef BIFROST_TEXTURE_H
#define BIFROST_TEXTURE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Nintendo DS 3D Texture & Palette VRAM Streaming + Decoding
 * =========================================================================
 * Freestanding C99 (no malloc, no stdio, zero writable globals) so it
 * compiles identically into tests, pc_previewer, nds, ctr_harness, and ARM11.
 */

#define BIFROST_TEX_VRAM_SIZE        (512u * 1024u) /* 512 KB (128 x 4 KB blocks) */
#define BIFROST_PLTT_VRAM_SIZE       (96u * 1024u)  /* 96 KB  (24 x 4 KB blocks)  */
#define BIFROST_TEX_BLOCK_SIZE       4096u
#define BIFROST_TEX_VRAM_BLOCKS      (BIFROST_TEX_VRAM_SIZE / BIFROST_TEX_BLOCK_SIZE)
#define BIFROST_PLTT_VRAM_BLOCKS     (BIFROST_PLTT_VRAM_SIZE / BIFROST_TEX_BLOCK_SIZE)

#define BIFROST_TEX_BANK_VRAM        0u
#define BIFROST_TEX_BANK_PLTT        1u

#define BIFROST_TEX_DELTA_FLAG_CLEAR (1u << 0u) /* Zero-fill byte_len; 0 trailing bytes */

/* DS TEXIMAGE_PARAM texture format values (bits [28:26]) */
typedef enum {
    BIFROST_TEX_FMT_NONE     = 0u,
    BIFROST_TEX_FMT_A3I5     = 1u,
    BIFROST_TEX_FMT_4COLOR   = 2u, /* 2bpp paletted (pltt_base << 3) */
    BIFROST_TEX_FMT_16COLOR  = 3u, /* 4bpp paletted (pltt_base << 4) */
    BIFROST_TEX_FMT_256COLOR = 4u, /* 8bpp paletted (pltt_base << 4) */
    BIFROST_TEX_FMT_4X4      = 5u, /* 4x4 texel-compressed + Slot 1  */
    BIFROST_TEX_FMT_A5I3     = 6u,
    BIFROST_TEX_FMT_DIRECT16 = 7u  /* Direct ABGR1555                */
} BifrostTexFormat;

/* DS TEXIMAGE_PARAM wrap/mode flags */
#define BIFROST_TEX_FLAG_REPEAT_S      (1u << 16u)
#define BIFROST_TEX_FLAG_REPEAT_T      (1u << 17u)
#define BIFROST_TEX_FLAG_FLIP_S        (1u << 18u)
#define BIFROST_TEX_FLAG_FLIP_T        (1u << 19u)
#define BIFROST_TEX_FLAG_COLOR0_TRANSP (1u << 29u)
#define BIFROST_TEX_COORD_MODE_MASK    (3u << 30u)

/* Header for one chunk inside BIFROST_PKT_TEX_DELTA (0x02), 8 bytes exact */
typedef struct {
    uint32_t dst_offset; /* Byte offset inside target bank             */
    uint16_t byte_len;   /* Byte count to write or zero-fill           */
    uint8_t  bank;       /* BIFROST_TEX_BANK_VRAM / BIFROST_TEX_BANK_PLTT */
    uint8_t  flags;      /* BIFROST_TEX_DELTA_FLAG_*                   */
} BifrostTexDeltaChunk;

typedef struct {
    uint8_t  tex_vram[BIFROST_TEX_VRAM_SIZE];
    uint8_t  pltt_vram[BIFROST_PLTT_VRAM_SIZE];
    uint32_t tex_gen;
    uint32_t pltt_gen;
    uint32_t tex_dirty_blocks[4];  /* 128 bits for 512 KB / 4 KB */
    uint32_t pltt_dirty_blocks[1]; /* 24 bits for 96 KB / 4 KB   */
} BifrostTexMemory;

typedef struct {
    uint32_t vram_offset;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t coord_mode;
    bool     repeat_s;
    bool     repeat_t;
    bool     flip_s;
    bool     flip_t;
    bool     color0_transparent;
} BifrostTexInfo;

void     bifrost_tex_mem_init(BifrostTexMemory *mem);
void     bifrost_tex_parse_param(uint32_t teximage_param, BifrostTexInfo *out);
uint32_t bifrost_tex_make_param(
    uint32_t vram_byte_off,
    uint32_t width,
    uint32_t height,
    uint32_t format,
    uint32_t flags
);

/* Appends one delta chunk (header + optional payload bytes) to buffer.
 * Returns new offset on success, or 0 on overflow/invalid args. */
size_t bifrost_tex_delta_append(
    uint8_t *buf,
    size_t cap,
    size_t cur_offset,
    uint8_t bank,
    uint32_t dst_offset,
    const void *data,
    uint16_t byte_len,
    uint8_t flags
);

/* Scans cur_vram vs shadow_vram in 4 KB blocks, emits dirty chunks into
 * out_delta, and updates shadow_vram only for emitted blocks.
 * Returns bytes written to out_delta. */
size_t bifrost_tex_diff_4kb_blocks(
    uint8_t *out_delta,
    size_t cap,
    uint8_t bank,
    const uint8_t *cur_vram,
    uint8_t *shadow_vram,
    size_t vram_bytes,
    size_t *out_blocks_emitted
);

/* Applies a BIFROST_PKT_TEX_DELTA payload into mem.
 * Returns number of chunks applied (>= 0), or -1 on malformed/OOB data. */
int bifrost_tex_apply_delta(
    BifrostTexMemory *mem,
    const void *delta_payload,
    size_t delta_len
);

/* Cooperative single-chunk step of bifrost_tex_apply_delta().
 * Applies at most one BifrostTexDeltaChunk at *cursor and advances *cursor.
 * Returns 1 when a chunk was applied, 0 when *cursor >= delta_len, or -1 on OOB. */
int bifrost_tex_apply_delta_step(
    BifrostTexMemory *mem,
    const void *delta_payload,
    size_t delta_len,
    size_t *cursor
);

/* Returns true if any 4 KB dirty block in mem overlaps this texture's texel,
 * Slot 1 index (for 4x4), or palette range (ignored for DIRECT16). */
bool bifrost_tex_overlaps_dirty(
    const BifrostTexMemory *mem,
    uint32_t teximage_param,
    uint32_t pltt_base
);

/* Clears all accumulated 4 KB dirty block flags in mem. */
void bifrost_tex_clear_dirty(BifrostTexMemory *mem);

/* Decodes a contiguous horizontal band [y_start, y_start + row_count) of a DS
 * texture into tightly packed RGBA8 (4 bytes/pixel). For 4x4 compressed
 * textures, y_start and row_count must be multiples of 4 (e.g. 8-row bands). */
bool bifrost_tex_decode_rgba8_rows(
    const BifrostTexMemory *mem,
    uint32_t teximage_param,
    uint32_t pltt_base,
    uint32_t y_start,
    uint32_t row_count,
    uint8_t *out_rgba8,
    size_t max_bytes
);

/* Decodes a DS texture from mem into tightly packed RGBA8 (4 bytes/pixel).
 * Returns true on success. */
bool bifrost_tex_decode_rgba8(
    const BifrostTexMemory *mem,
    uint32_t teximage_param,
    uint32_t pltt_base,
    uint8_t *out_rgba8,
    size_t max_bytes
);

/* Converts linear RGBA8 pixels into PICA200 8x8 Morton Z-order 16-bit texels
 * (GPU_RGBA5551 when use_rgba4=false, GPU_RGBA4 when use_rgba4=true).
 * Width and height must be >= 8 and multiples of 8. */
bool bifrost_tex_swizzle_pica16(
    const uint8_t *rgba8,
    uint32_t width,
    uint32_t height,
    bool use_rgba4,
    uint16_t *out_tiled_16
);

#ifdef __cplusplus
}
#endif

#endif /* BIFROST_TEXTURE_H */
