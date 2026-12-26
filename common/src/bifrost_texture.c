#include "bifrost_texture.h"
#include <string.h>

static inline uint16_t read_le16_wrapped(const uint8_t *mem, size_t mem_size, size_t addr) {
    if (mem_size < 2u || addr + 2u > mem_size) {
        return 0u;
    }
    return (uint16_t)((uint16_t)mem[addr] | ((uint16_t)mem[addr + 1u] << 8u));
}

static inline void rgb555_to_rgb8(uint16_t c, uint8_t *r, uint8_t *g, uint8_t *b) {
    uint32_t r5 = (uint32_t)(c & 0x1Fu);
    uint32_t g5 = (uint32_t)((c >> 5u) & 0x1Fu);
    uint32_t b5 = (uint32_t)((c >> 10u) & 0x1Fu);
    *r = (uint8_t)((r5 << 3u) | (r5 >> 2u));
    *g = (uint8_t)((g5 << 3u) | (g5 >> 2u));
    *b = (uint8_t)((b5 << 3u) | (b5 >> 2u));
}

static inline void write_rgba8(uint8_t *dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    dst[0] = r;
    dst[1] = g;
    dst[2] = b;
    dst[3] = a;
}

static inline uint8_t expand_a5_to_a8(uint32_t a5) {
    a5 &= 0x1Fu;
    return (uint8_t)((a5 << 3u) | (a5 >> 2u));
}

static inline uint8_t expand_a3_to_a8(uint32_t a3) {
    a3 &= 0x7u;
    uint32_t a5 = (a3 << 2u) | (a3 >> 1u);
    return expand_a5_to_a8(a5);
}

static inline uint16_t blend_rgb555_half(uint16_t c0, uint16_t c1) {
    uint32_t r = (((uint32_t)(c0 & 0x1Fu)) + ((uint32_t)(c1 & 0x1Fu))) >> 1u;
    uint32_t g = (((uint32_t)((c0 >> 5u) & 0x1Fu)) + ((uint32_t)((c1 >> 5u) & 0x1Fu))) >> 1u;
    uint32_t b = (((uint32_t)((c0 >> 10u) & 0x1Fu)) + ((uint32_t)((c1 >> 10u) & 0x1Fu))) >> 1u;
    return (uint16_t)(r | (g << 5u) | (b << 10u));
}

static inline uint16_t blend_rgb555_5_3(uint16_t c0, uint16_t c1) {
    uint32_t r = ((uint32_t)(c0 & 0x1Fu) * 5u + (uint32_t)(c1 & 0x1Fu) * 3u) >> 3u;
    uint32_t g = ((uint32_t)((c0 >> 5u) & 0x1Fu) * 5u + (uint32_t)((c1 >> 5u) & 0x1Fu) * 3u) >> 3u;
    uint32_t b = ((uint32_t)((c0 >> 10u) & 0x1Fu) * 5u + (uint32_t)((c1 >> 10u) & 0x1Fu) * 3u) >> 3u;
    return (uint16_t)(r | (g << 5u) | (b << 10u));
}

static uint32_t encode_dim(uint32_t dim) {
    uint32_t shift = 0u;
    uint32_t val = 8u;
    while (shift < 7u && val < dim) {
        val <<= 1u;
        shift++;
    }
    return shift;
}

void bifrost_tex_mem_init(BifrostTexMemory *mem) {
    if (!mem) return;
    memset(mem, 0, sizeof(*mem));
    mem->tex_gen = 1u;
    mem->pltt_gen = 1u;
}

void bifrost_tex_parse_param(uint32_t teximage_param, BifrostTexInfo *out) {
    if (!out) return;
    out->vram_offset        = (teximage_param & 0xFFFFu) << 3u;
    out->repeat_s           = (teximage_param & BIFROST_TEX_FLAG_REPEAT_S) != 0u;
    out->repeat_t           = (teximage_param & BIFROST_TEX_FLAG_REPEAT_T) != 0u;
    out->flip_s             = (teximage_param & BIFROST_TEX_FLAG_FLIP_S) != 0u;
    out->flip_t             = (teximage_param & BIFROST_TEX_FLAG_FLIP_T) != 0u;
    out->width              = 8u << ((teximage_param >> 20u) & 7u);
    out->height             = 8u << ((teximage_param >> 23u) & 7u);
    out->format             = (teximage_param >> 26u) & 7u;
    out->color0_transparent = (teximage_param & BIFROST_TEX_FLAG_COLOR0_TRANSP) != 0u;
    out->coord_mode         = (teximage_param >> 30u) & 3u;
}

uint32_t bifrost_tex_make_param(
    uint32_t vram_byte_off,
    uint32_t width,
    uint32_t height,
    uint32_t format,
    uint32_t flags
) {
    uint32_t p = ((vram_byte_off >> 3u) & 0xFFFFu);
    p |= (encode_dim(width) << 20u);
    p |= (encode_dim(height) << 23u);
    p |= ((format & 7u) << 26u);
    p |= (flags & (BIFROST_TEX_FLAG_REPEAT_S |
                   BIFROST_TEX_FLAG_REPEAT_T |
                   BIFROST_TEX_FLAG_FLIP_S |
                   BIFROST_TEX_FLAG_FLIP_T |
                   BIFROST_TEX_FLAG_COLOR0_TRANSP |
                   BIFROST_TEX_COORD_MODE_MASK));
    return p;
}

size_t bifrost_tex_delta_append(
    uint8_t *buf,
    size_t cap,
    size_t cur_offset,
    uint8_t bank,
    uint32_t dst_offset,
    const void *data,
    uint16_t byte_len,
    uint8_t flags
) {
    if (!buf || cur_offset > cap) {
        return 0u;
    }
    if (bank != BIFROST_TEX_BANK_VRAM && bank != BIFROST_TEX_BANK_PLTT) {
        return 0u;
    }
    const bool is_clear = (flags & BIFROST_TEX_DELTA_FLAG_CLEAR) != 0u;
    if (!is_clear && byte_len > 0u && !data) {
        return 0u;
    }

    const size_t data_bytes = is_clear ? 0u : (size_t)byte_len;
    const size_t need = sizeof(BifrostTexDeltaChunk) + data_bytes;
    if (need > (cap - cur_offset)) {
        return 0u;
    }

    BifrostTexDeltaChunk ch;
    ch.dst_offset = dst_offset;
    ch.byte_len   = byte_len;
    ch.bank       = bank;
    ch.flags      = flags;

    memcpy(buf + cur_offset, &ch, sizeof(ch));
    if (data_bytes > 0u) {
        memcpy(buf + cur_offset + sizeof(ch), data, data_bytes);
    }
    return cur_offset + need;
}

size_t bifrost_tex_diff_4kb_blocks(
    uint8_t *out_delta,
    size_t cap,
    uint8_t bank,
    const uint8_t *cur_vram,
    uint8_t *shadow_vram,
    size_t vram_bytes,
    size_t *out_blocks_emitted
) {
    if (out_blocks_emitted) {
        *out_blocks_emitted = 0u;
    }
    if (!out_delta || !cur_vram || !shadow_vram) {
        return 0u;
    }

    size_t offset = 0u;
    size_t emitted = 0u;

    for (size_t blk_off = 0u; blk_off < vram_bytes; blk_off += BIFROST_TEX_BLOCK_SIZE) {
        size_t blk_len = vram_bytes - blk_off;
        if (blk_len > BIFROST_TEX_BLOCK_SIZE) {
            blk_len = BIFROST_TEX_BLOCK_SIZE;
        }
        if (memcmp(cur_vram + blk_off, shadow_vram + blk_off, blk_len) == 0) {
            continue;
        }

        /* Check if entire dirty block is zero so we can emit compact CLEAR chunk */
        bool all_zero = true;
        for (size_t i = 0u; i < blk_len; i++) {
            if (cur_vram[blk_off + i] != 0u) {
                all_zero = false;
                break;
            }
        }

        size_t next = bifrost_tex_delta_append(
            out_delta,
            cap,
            offset,
            bank,
            (uint32_t)blk_off,
            all_zero ? NULL : (cur_vram + blk_off),
            (uint16_t)blk_len,
            all_zero ? (uint8_t)BIFROST_TEX_DELTA_FLAG_CLEAR : 0u
        );
        if (next == 0u) {
            break; /* Output buffer full; un-emitted blocks stay dirty for next frame */
        }

        memcpy(shadow_vram + blk_off, cur_vram + blk_off, blk_len);
        offset = next;
        emitted++;
    }

    if (out_blocks_emitted) {
        *out_blocks_emitted = emitted;
    }
    return offset;
}

static void mark_dirty_range(uint32_t *dirty_bits, uint32_t max_blocks, uint32_t off, uint32_t len) {
    if (len == 0u) return;
    uint32_t first_blk = off / BIFROST_TEX_BLOCK_SIZE;
    uint32_t last_blk  = (off + len - 1u) / BIFROST_TEX_BLOCK_SIZE;
    if (last_blk >= max_blocks) {
        last_blk = max_blocks - 1u;
    }
    for (uint32_t b = first_blk; b <= last_blk; b++) {
        dirty_bits[b >> 5u] |= (1u << (b & 31u));
    }
}

int bifrost_tex_apply_delta_step(
    BifrostTexMemory *mem,
    const void *delta_payload,
    size_t delta_len,
    size_t *cursor
) {
    if (!mem || !cursor || (!delta_payload && delta_len > 0u)) {
        return -1;
    }
    size_t pos = *cursor;
    if (pos >= delta_len) {
        return 0;
    }
    if ((delta_len - pos) < sizeof(BifrostTexDeltaChunk)) {
        return -1;
    }

    const uint8_t *bytes = (const uint8_t *)delta_payload;
    BifrostTexDeltaChunk ch;
    memcpy(&ch, bytes + pos, sizeof(ch));
    pos += sizeof(ch);

    uint8_t *dst_bank = NULL;
    size_t bank_size = 0u;
    if (ch.bank == BIFROST_TEX_BANK_VRAM) {
        dst_bank = mem->tex_vram;
        bank_size = BIFROST_TEX_VRAM_SIZE;
    } else if (ch.bank == BIFROST_TEX_BANK_PLTT) {
        dst_bank = mem->pltt_vram;
        bank_size = BIFROST_PLTT_VRAM_SIZE;
    } else {
        return -1;
    }

    if ((size_t)ch.dst_offset > bank_size || (size_t)ch.byte_len > (bank_size - (size_t)ch.dst_offset)) {
        return -1;
    }

    const bool is_clear = (ch.flags & BIFROST_TEX_DELTA_FLAG_CLEAR) != 0u;
    bool changed = false;

    if (is_clear) {
        if (ch.byte_len > 0u) {
            for (size_t i = 0u; i < (size_t)ch.byte_len; i++) {
                if (dst_bank[ch.dst_offset + i] != 0u) {
                    changed = true;
                    break;
                }
            }
            if (changed) {
                memset(dst_bank + ch.dst_offset, 0, ch.byte_len);
            }
        }
    } else {
        if ((size_t)ch.byte_len > (delta_len - pos)) {
            return -1;
        }
        if (ch.byte_len > 0u) {
            if (memcmp(dst_bank + ch.dst_offset, bytes + pos, ch.byte_len) != 0) {
                memcpy(dst_bank + ch.dst_offset, bytes + pos, ch.byte_len);
                changed = true;
            }
            pos += (size_t)ch.byte_len;
        }
    }

    if (changed) {
        if (ch.bank == BIFROST_TEX_BANK_VRAM) {
            mem->tex_gen++;
            mark_dirty_range(mem->tex_dirty_blocks, BIFROST_TEX_VRAM_BLOCKS, ch.dst_offset, ch.byte_len);
        } else {
            mem->pltt_gen++;
            mark_dirty_range(mem->pltt_dirty_blocks, BIFROST_PLTT_VRAM_BLOCKS, ch.dst_offset, ch.byte_len);
        }
    }

    *cursor = pos;
    return 1;
}

int bifrost_tex_apply_delta(
    BifrostTexMemory *mem,
    const void *delta_payload,
    size_t delta_len
) {
    if (!mem || (!delta_payload && delta_len > 0u)) {
        return -1;
    }

    size_t pos = 0u;
    int chunks_applied = 0;
    while (pos < delta_len) {
        int rc = bifrost_tex_apply_delta_step(mem, delta_payload, delta_len, &pos);
        if (rc < 0) {
            return -1;
        }
        chunks_applied += rc;
    }
    return chunks_applied;
}

static bool dirty_range_overlaps(
    const uint32_t *dirty_bits,
    uint32_t max_blocks,
    uint32_t off,
    uint32_t len
) {
    if (len == 0u || max_blocks == 0u) {
        return false;
    }
    uint32_t b0 = off / BIFROST_TEX_BLOCK_SIZE;
    if (b0 >= max_blocks) {
        return false;
    }
    uint32_t b1 = (off + len - 1u) / BIFROST_TEX_BLOCK_SIZE;
    if (b1 >= max_blocks) {
        b1 = max_blocks - 1u;
    }
    for (uint32_t b = b0; b <= b1; b++) {
        if ((dirty_bits[b >> 5u] & (1u << (b & 31u))) != 0u) {
            return true;
        }
    }
    return false;
}

bool bifrost_tex_overlaps_dirty(
    const BifrostTexMemory *mem,
    uint32_t teximage_param,
    uint32_t pltt_base
) {
    if (!mem) {
        return false;
    }
    uint32_t any_tex = mem->tex_dirty_blocks[0] | mem->tex_dirty_blocks[1] |
                       mem->tex_dirty_blocks[2] | mem->tex_dirty_blocks[3];
    uint32_t any_pltt = mem->pltt_dirty_blocks[0];
    if (any_tex == 0u && any_pltt == 0u) {
        return false;
    }

    BifrostTexInfo info;
    bifrost_tex_parse_param(teximage_param, &info);
    if (info.format == BIFROST_TEX_FMT_NONE) {
        return false;
    }

    uint32_t pixels = info.width * info.height;
    uint32_t tex_bytes = 0u;
    switch (info.format) {
        case BIFROST_TEX_FMT_A3I5:
        case BIFROST_TEX_FMT_256COLOR:
        case BIFROST_TEX_FMT_A5I3:
            tex_bytes = pixels;
            break;
        case BIFROST_TEX_FMT_4COLOR:
        case BIFROST_TEX_FMT_4X4:
            tex_bytes = pixels >> 2u;
            break;
        case BIFROST_TEX_FMT_16COLOR:
            tex_bytes = pixels >> 1u;
            break;
        case BIFROST_TEX_FMT_DIRECT16:
            tex_bytes = pixels << 1u;
            break;
        default:
            return false;
    }

    /* 1. Primary texel range (wrapped modulo 512 KB texture VRAM) */
    if (any_tex != 0u && tex_bytes > 0u) {
        uint32_t start = info.vram_offset & (BIFROST_TEX_VRAM_SIZE - 1u);
        if (tex_bytes >= BIFROST_TEX_VRAM_SIZE) {
            return true;
        }
        if (start + tex_bytes <= BIFROST_TEX_VRAM_SIZE) {
            if (dirty_range_overlaps(mem->tex_dirty_blocks, BIFROST_TEX_VRAM_BLOCKS, start, tex_bytes)) {
                return true;
            }
        } else {
            uint32_t first_part = BIFROST_TEX_VRAM_SIZE - start;
            if (dirty_range_overlaps(mem->tex_dirty_blocks, BIFROST_TEX_VRAM_BLOCKS, start, first_part) ||
                dirty_range_overlaps(mem->tex_dirty_blocks, BIFROST_TEX_VRAM_BLOCKS, 0u, tex_bytes - first_part)) {
                return true;
            }
        }
    }

    /* 2. Format-specific Slot 1 index table (4x4) and palette range */
    uint32_t pal_base_4 = (pltt_base & 0x1FFFu) << 4u;
    switch (info.format) {
        case BIFROST_TEX_FMT_4X4: {
            if (any_tex != 0u) {
                if (tex_bytes > 0u &&
                    ((info.vram_offset ^ (info.vram_offset + tex_bytes - 1u)) & ~0x1FFFFu) == 0u) {
                    uint32_t idx_off = 0x20000u + ((info.vram_offset & 0x1FFFFu) >> 1u) +
                                       ((info.vram_offset & 0x40000u) ? 0x10000u : 0u);
                    uint32_t idx_len = (tex_bytes >> 1u);
                    if (idx_len < 2u) {
                        idx_len = 2u;
                    }
                    if (dirty_range_overlaps(mem->tex_dirty_blocks, BIFROST_TEX_VRAM_BLOCKS, idx_off, idx_len)) {
                        return true;
                    }
                } else if (mem->tex_dirty_blocks[1] != 0u) {
                    return true;
                }
            }
            if (any_pltt != 0u && pal_base_4 < BIFROST_PLTT_VRAM_SIZE) {
                if (dirty_range_overlaps(mem->pltt_dirty_blocks, BIFROST_PLTT_VRAM_BLOCKS,
                                         pal_base_4, BIFROST_PLTT_VRAM_SIZE - pal_base_4)) {
                    return true;
                }
            }
            return false;
        }
        case BIFROST_TEX_FMT_A3I5:
            return (any_pltt != 0u) &&
                   dirty_range_overlaps(mem->pltt_dirty_blocks, BIFROST_PLTT_VRAM_BLOCKS, pal_base_4, 64u);
        case BIFROST_TEX_FMT_4COLOR: {
            uint32_t pal_base_3 = (pltt_base & 0x1FFFu) << 3u;
            return (any_pltt != 0u) &&
                   dirty_range_overlaps(mem->pltt_dirty_blocks, BIFROST_PLTT_VRAM_BLOCKS, pal_base_3, 8u);
        }
        case BIFROST_TEX_FMT_16COLOR:
            return (any_pltt != 0u) &&
                   dirty_range_overlaps(mem->pltt_dirty_blocks, BIFROST_PLTT_VRAM_BLOCKS, pal_base_4, 32u);
        case BIFROST_TEX_FMT_256COLOR:
            return (any_pltt != 0u) &&
                   dirty_range_overlaps(mem->pltt_dirty_blocks, BIFROST_PLTT_VRAM_BLOCKS, pal_base_4, 512u);
        case BIFROST_TEX_FMT_A5I3:
            return (any_pltt != 0u) &&
                   dirty_range_overlaps(mem->pltt_dirty_blocks, BIFROST_PLTT_VRAM_BLOCKS, pal_base_4, 16u);
        case BIFROST_TEX_FMT_DIRECT16:
        default:
            return false;
    }
}

void bifrost_tex_clear_dirty(BifrostTexMemory *mem) {
    if (!mem) {
        return;
    }
    mem->tex_dirty_blocks[0] = 0u;
    mem->tex_dirty_blocks[1] = 0u;
    mem->tex_dirty_blocks[2] = 0u;
    mem->tex_dirty_blocks[3] = 0u;
    mem->pltt_dirty_blocks[0] = 0u;
}

static void decode_4x4_palette_entry(
    const uint8_t *pltt,
    size_t pal_addr,
    uint32_t mode,
    uint32_t idx,
    uint8_t *out_rgba
) {
    uint16_t c0 = read_le16_wrapped(pltt, BIFROST_PLTT_VRAM_SIZE, pal_addr);
    uint16_t c1 = read_le16_wrapped(pltt, BIFROST_PLTT_VRAM_SIZE, pal_addr + 2u);
    uint16_t c = 0u;
    uint8_t a = 255u;

    switch (mode & 3u) {
        case 0u:
            if (idx == 0u) c = c0;
            else if (idx == 1u) c = c1;
            else if (idx == 2u) c = read_le16_wrapped(pltt, BIFROST_PLTT_VRAM_SIZE, pal_addr + 4u);
            else a = 0u;
            break;
        case 1u:
            if (idx == 0u) c = c0;
            else if (idx == 1u) c = c1;
            else if (idx == 2u) c = blend_rgb555_half(c0, c1);
            else a = 0u;
            break;
        case 2u:
            if (idx == 0u) c = c0;
            else if (idx == 1u) c = c1;
            else if (idx == 2u) c = read_le16_wrapped(pltt, BIFROST_PLTT_VRAM_SIZE, pal_addr + 4u);
            else c = read_le16_wrapped(pltt, BIFROST_PLTT_VRAM_SIZE, pal_addr + 6u);
            break;
        case 3u:
        default:
            if (idx == 0u) c = c0;
            else if (idx == 1u) c = c1;
            else if (idx == 2u) c = blend_rgb555_5_3(c0, c1);
            else c = blend_rgb555_5_3(c1, c0);
            break;
    }

    if (a == 0u) {
        write_rgba8(out_rgba, 0u, 0u, 0u, 0u);
    } else {
        uint8_t r, g, b;
        rgb555_to_rgb8(c, &r, &g, &b);
        write_rgba8(out_rgba, r, g, b, a);
    }
}

bool bifrost_tex_decode_rgba8_rows(
    const BifrostTexMemory *mem,
    uint32_t teximage_param,
    uint32_t pltt_base,
    uint32_t y_start,
    uint32_t row_count,
    uint8_t *out_rgba8,
    size_t max_bytes
) {
    if (!mem || !out_rgba8) {
        return false;
    }

    BifrostTexInfo info;
    bifrost_tex_parse_param(teximage_param, &info);
    if (info.format == BIFROST_TEX_FMT_NONE) {
        return false;
    }
    if (y_start > info.height || row_count > (info.height - y_start)) {
        return false;
    }
    if (row_count == 0u) {
        return true;
    }

    const size_t start_px = (size_t)y_start * (size_t)info.width;
    const size_t row_pixels = (size_t)row_count * (size_t)info.width;
    const size_t needed_bytes = row_pixels * 4u;
    if (needed_bytes > max_bytes) {
        return false;
    }

    const uint8_t *vram = mem->tex_vram;
    const uint8_t *pltt = mem->pltt_vram;
    const size_t vram_off = (size_t)info.vram_offset;
    const size_t pal_base_4 = ((size_t)(pltt_base & 0x1FFFu)) << 4u;
    const size_t pal_base_3 = ((size_t)(pltt_base & 0x1FFFu)) << 3u;

    switch (info.format) {
        case BIFROST_TEX_FMT_A3I5: {
            for (size_t i = 0u; i < row_pixels; i++) {
                uint8_t texel = vram[(vram_off + start_px + i) & (BIFROST_TEX_VRAM_SIZE - 1u)];
                size_t idx = (size_t)(texel & 0x1Fu);
                uint8_t a = expand_a3_to_a8((uint32_t)(texel >> 5u));
                uint16_t c = read_le16_wrapped(pltt, BIFROST_PLTT_VRAM_SIZE, pal_base_4 + idx * 2u);
                uint8_t r, g, b;
                rgb555_to_rgb8(c, &r, &g, &b);
                write_rgba8(out_rgba8 + i * 4u, r, g, b, a);
            }
            return true;
        }

        case BIFROST_TEX_FMT_4COLOR: {
            for (size_t i = 0u; i < row_pixels; i++) {
                size_t g = start_px + i;
                uint8_t packed = vram[(vram_off + (g >> 2u)) & (BIFROST_TEX_VRAM_SIZE - 1u)];
                size_t idx = (size_t)((packed >> ((g & 3u) * 2u)) & 3u);
                if (info.color0_transparent && idx == 0u) {
                    write_rgba8(out_rgba8 + i * 4u, 0u, 0u, 0u, 0u);
                } else {
                    uint16_t c = read_le16_wrapped(pltt, BIFROST_PLTT_VRAM_SIZE, pal_base_3 + idx * 2u);
                    uint8_t r, g, b;
                    rgb555_to_rgb8(c, &r, &g, &b);
                    write_rgba8(out_rgba8 + i * 4u, r, g, b, 255u);
                }
            }
            return true;
        }

        case BIFROST_TEX_FMT_16COLOR: {
            for (size_t i = 0u; i < row_pixels; i++) {
                size_t g = start_px + i;
                uint8_t packed = vram[(vram_off + (g >> 1u)) & (BIFROST_TEX_VRAM_SIZE - 1u)];
                size_t idx = (size_t)((g & 1u) ? (packed >> 4u) : (packed & 0xFu));
                if (info.color0_transparent && idx == 0u) {
                    write_rgba8(out_rgba8 + i * 4u, 0u, 0u, 0u, 0u);
                } else {
                    uint16_t c = read_le16_wrapped(pltt, BIFROST_PLTT_VRAM_SIZE, pal_base_4 + idx * 2u);
                    uint8_t r, g, b;
                    rgb555_to_rgb8(c, &r, &g, &b);
                    write_rgba8(out_rgba8 + i * 4u, r, g, b, 255u);
                }
            }
            return true;
        }

        case BIFROST_TEX_FMT_256COLOR: {
            for (size_t i = 0u; i < row_pixels; i++) {
                size_t idx = (size_t)vram[(vram_off + start_px + i) & (BIFROST_TEX_VRAM_SIZE - 1u)];
                if (info.color0_transparent && idx == 0u) {
                    write_rgba8(out_rgba8 + i * 4u, 0u, 0u, 0u, 0u);
                } else {
                    uint16_t c = read_le16_wrapped(pltt, BIFROST_PLTT_VRAM_SIZE, pal_base_4 + idx * 2u);
                    uint8_t r, g, b;
                    rgb555_to_rgb8(c, &r, &g, &b);
                    write_rgba8(out_rgba8 + i * 4u, r, g, b, 255u);
                }
            }
            return true;
        }

        case BIFROST_TEX_FMT_4X4: {
            if (((y_start & 3u) != 0u) || ((row_count & 3u) != 0u)) {
                return false;
            }
            const size_t blocks_x = (size_t)info.width >> 2u;
            const size_t by_start = (size_t)y_start >> 2u;
            const size_t by_end   = by_start + ((size_t)row_count >> 2u);
            size_t block_idx = by_start * blocks_x;

            for (size_t by = by_start; by < by_end; by++) {
                for (size_t bx = 0u; bx < blocks_x; bx++, block_idx++) {
                    size_t tex_addr = (vram_off + block_idx * 4u) & (BIFROST_TEX_VRAM_SIZE - 1u);
                    size_t pal_idx_addr = 0x20000u + ((tex_addr & 0x1FFFFu) >> 1u) +
                                          ((tex_addr & 0x40000u) ? 0x10000u : 0u);
                    uint16_t pal_data = read_le16_wrapped(vram, BIFROST_TEX_VRAM_SIZE, pal_idx_addr);
                    uint32_t mode = (uint32_t)((pal_data >> 14u) & 3u);
                    size_t pal_addr = pal_base_4 + ((size_t)(pal_data & 0x3FFFu) << 2u);

                    for (size_t ty = 0u; ty < 4u; ty++) {
                        uint8_t row_bits = vram[(tex_addr + ty) & (BIFROST_TEX_VRAM_SIZE - 1u)];
                        size_t local_py = (by - by_start) * 4u + ty;
                        for (size_t tx = 0u; tx < 4u; tx++) {
                            uint32_t idx = (uint32_t)((row_bits >> (tx * 2u)) & 3u);
                            size_t px = bx * 4u + tx;
                            decode_4x4_palette_entry(
                                pltt, pal_addr, mode, idx,
                                out_rgba8 + (local_py * (size_t)info.width + px) * 4u
                            );
                        }
                    }
                }
            }
            return true;
        }

        case BIFROST_TEX_FMT_A5I3: {
            for (size_t i = 0u; i < row_pixels; i++) {
                uint8_t texel = vram[(vram_off + start_px + i) & (BIFROST_TEX_VRAM_SIZE - 1u)];
                size_t idx = (size_t)(texel & 0x7u);
                uint8_t a = expand_a5_to_a8((uint32_t)(texel >> 3u));
                uint16_t c = read_le16_wrapped(pltt, BIFROST_PLTT_VRAM_SIZE, pal_base_4 + idx * 2u);
                uint8_t r, g, b;
                rgb555_to_rgb8(c, &r, &g, &b);
                write_rgba8(out_rgba8 + i * 4u, r, g, b, a);
            }
            return true;
        }

        case BIFROST_TEX_FMT_DIRECT16: {
            for (size_t i = 0u; i < row_pixels; i++) {
                size_t addr = (vram_off + (start_px + i) * 2u) & (BIFROST_TEX_VRAM_SIZE - 1u);
                uint16_t c = read_le16_wrapped(vram, BIFROST_TEX_VRAM_SIZE, addr);
                uint8_t r, g, b;
                rgb555_to_rgb8(c, &r, &g, &b);
                uint8_t a = (c & 0x8000u) ? 255u : 0u;
                write_rgba8(out_rgba8 + i * 4u, r, g, b, a);
            }
            return true;
        }

        default:
            return false;
    }
}

bool bifrost_tex_decode_rgba8(
    const BifrostTexMemory *mem,
    uint32_t teximage_param,
    uint32_t pltt_base,
    uint8_t *out_rgba8,
    size_t max_bytes
) {
    BifrostTexInfo info;
    bifrost_tex_parse_param(teximage_param, &info);
    if (info.format == BIFROST_TEX_FMT_NONE) {
        return false;
    }
    return bifrost_tex_decode_rgba8_rows(
        mem, teximage_param, pltt_base, 0u, info.height, out_rgba8, max_bytes
    );
}

bool bifrost_tex_swizzle_pica16(
    const uint8_t *rgba8,
    uint32_t width,
    uint32_t height,
    bool use_rgba4,
    uint16_t *out_tiled_16
) {
    static const uint8_t morton_x[8] = { 0u, 1u, 4u, 5u, 16u, 17u, 20u, 21u };

    if (!rgba8 || !out_tiled_16) {
        return false;
    }
    if (width < 8u || height < 8u || ((width & 7u) != 0u) || ((height & 7u) != 0u)) {
        return false;
    }

    const uint32_t tiles_x = width >> 3u;
    for (uint32_t y = 0u; y < height; y++) {
        /* Flip vertically to match PICA200 bottom-up V texture origin (v=0 is bottom row) */
        const uint32_t dy = (height - 1u) - y;
        const uint32_t ty = dy >> 3u;
        const uint32_t my = (uint32_t)morton_x[dy & 7u] << 1u;
        const uint8_t *row = rgba8 + (size_t)y * (size_t)width * 4u;
        for (uint32_t x = 0u; x < width; x++) {
            const uint8_t *px = row + (size_t)x * 4u;
            uint16_t packed;
            if (use_rgba4) {
                packed = (uint16_t)(((uint16_t)(px[0] >> 4u) << 12u) |
                                    ((uint16_t)(px[1] >> 4u) << 8u)  |
                                    ((uint16_t)(px[2] >> 4u) << 4u)  |
                                    ((uint16_t)(px[3] >> 4u)));
            } else {
                packed = (uint16_t)(((uint16_t)(px[0] >> 3u) << 11u) |
                                    ((uint16_t)(px[1] >> 3u) << 6u)  |
                                    ((uint16_t)(px[2] >> 3u) << 1u)  |
                                    ((px[3] >= 128u) ? 1u : 0u));
            }
            uint32_t tile_idx = ty * tiles_x + (x >> 3u);
            uint32_t morton = (uint32_t)morton_x[x & 7u] | my;
            out_tiled_16[(tile_idx << 6u) | morton] = packed;
        }
    }
    return true;
}
