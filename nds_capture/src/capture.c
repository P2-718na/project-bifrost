/*
 * nds_capture/src/capture.c
 *
 * Freestanding ARM9 GXFIFO & Texture VRAM capture runtime for commercial DS
 * titles (Phase 4: Mario Kart DS). Zero libc, zero writable .data/.bss globals;
 * all state resides at BIFROST_CAP_STATE_BASE (0x02410000) in Extended RAM.
 */

#include "bifrost_capture.h"

#define REG_DISPCNT_A         (*(volatile uint32_t *)0x04000000u)
#define REG_VCOUNT            (*(volatile uint16_t *)0x04000006u)
#define REG_MASTER_BRIGHT_A   (*(volatile uint16_t *)0x0400006Cu)
#define REG_VRAMCNT_A         (*(volatile uint8_t  *)0x04000240u)
#define REG_GXFIFO            (*(volatile uint32_t *)0x04000400u)
#define VRAM_A_LCD_PTR        ((volatile uint32_t *)0x06800000u)

#define VRAM_A_LCD_VAL        0x80u
#define DISPCNT_FORCED_BLANK  (1u << 7u)
#define DISPCNT_MODE_MASK     0x000F0000u
#define DISPCNT_MODE_FB0      0x00020000u

#define BIFROST_BUNDLE_MAX_PAYLOAD 65000u

_Static_assert(BIFROST_CAP_STATE_BASE + sizeof(BifrostCapState) <= 0x02660000u,
               "BifrostCapState exceeds safe DSi-mode ExtRAM headroom below 0x02680000");

/* Minimal freestanding memory primitives required by bifrost_protocol/texture */
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s | n) & 3u) == 0u) {
        uint32_t *d32 = (uint32_t *)d;
        const uint32_t *s32 = (const uint32_t *)s;
        size_t w = n >> 2u;
        while (w >= 4u) {
            uint32_t v0 = s32[0];
            uint32_t v1 = s32[1];
            uint32_t v2 = s32[2];
            uint32_t v3 = s32[3];
            d32[0] = v0;
            d32[1] = v1;
            d32[2] = v2;
            d32[3] = v3;
            s32 += 4;
            d32 += 4;
            w -= 4u;
        }
        while (w-- > 0u) {
            *d32++ = *s32++;
        }
        return dst;
    }
    while (n-- > 0u) {
        *d++ = *s++;
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    uint8_t v = (uint8_t)c;
    if ((((uintptr_t)d | n) & 3u) == 0u) {
        uint32_t v32 = (uint32_t)v;
        v32 |= v32 << 8u;
        v32 |= v32 << 16u;
        uint32_t *d32 = (uint32_t *)d;
        size_t w = n >> 2u;
        while (w-- > 0u) {
            *d32++ = v32;
        }
        return dst;
    }
    while (n-- > 0u) {
        *d++ = v;
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    if ((((uintptr_t)pa | (uintptr_t)pb | n) & 3u) == 0u) {
        const uint32_t *a32 = (const uint32_t *)pa;
        const uint32_t *b32 = (const uint32_t *)pb;
        size_t w = n >> 2u;
        while (w-- > 0u) {
            if (*a32 != *b32) {
                pa = (const uint8_t *)a32;
                pb = (const uint8_t *)b32;
                for (size_t k = 0u; k < 4u; k++) {
                    if (pa[k] != pb[k]) return (int)pa[k] - (int)pb[k];
                }
            }
            a32++;
            b32++;
        }
        return 0;
    }
    while (n-- > 0u) {
        if (*pa != *pb) return (int)*pa - (int)*pb;
        pa++;
        pb++;
    }
    return 0;
}

/* Inline GX command param-word lookup (avoids linking libm from bifrost_gxfifo.c) */
static uint32_t cap_cmd_param_words(uint8_t cmd) {
    switch (cmd) {
        case GX_CMD_NOP:            return 0u;
        case GX_CMD_MTX_MODE:       return 1u;
        case GX_CMD_MTX_PUSH:       return 0u;
        case GX_CMD_MTX_POP:        return 1u;
        case GX_CMD_MTX_STORE:      return 1u;
        case GX_CMD_MTX_RESTORE:    return 1u;
        case GX_CMD_MTX_IDENTITY:   return 0u;
        case GX_CMD_MTX_LOAD_4x4:   return 16u;
        case GX_CMD_MTX_LOAD_4x3:   return 12u;
        case GX_CMD_MTX_MULT_4x4:   return 16u;
        case GX_CMD_MTX_MULT_4x3:   return 12u;
        case GX_CMD_MTX_MULT_3x3:   return 9u;
        case GX_CMD_MTX_SCALE:      return 3u;
        case GX_CMD_MTX_TRANS:      return 3u;
        case GX_CMD_COLOR:          return 1u;
        case GX_CMD_NORMAL:         return 1u;
        case GX_CMD_TEXCOORD:       return 1u;
        case GX_CMD_VTX_16:         return 2u;
        case GX_CMD_VTX_10:         return 1u;
        case GX_CMD_VTX_XY:         return 1u;
        case GX_CMD_VTX_XZ:         return 1u;
        case GX_CMD_VTX_YZ:         return 1u;
        case GX_CMD_VTX_DIFF:       return 1u;
        case GX_CMD_POLYGON_ATTR:   return 1u;
        case GX_CMD_TEXIMAGE_PARAM: return 1u;
        case GX_CMD_PLTT_BASE:      return 1u;
        case GX_CMD_DIF_AMB:        return 1u;
        case GX_CMD_SPE_EMI:        return 1u;
        case GX_CMD_LIGHT_VECTOR:   return 1u;
        case GX_CMD_LIGHT_COLOR:    return 1u;
        case GX_CMD_SHININESS:      return 32u;
        case GX_CMD_BEGIN_VTXS:     return 1u;
        case GX_CMD_END_VTXS:       return 0u;
        case GX_CMD_SWAP_BUFFERS:   return 1u;
        case GX_CMD_VIEWPORT:       return 1u;
        case GX_CMD_BOX_TEST:       return 3u;
        case GX_CMD_POS_TEST:       return 2u;
        case GX_CMD_VEC_TEST:       return 1u;
        case GX_CMD_BIFROST_CALL_DL: return 1u;
        default:                    return 0u;
    }
}

static inline void cap_gxw_init(BifrostCapState *st) {
    st->gxw.buf       = st->gx_words;
    st->gxw.cap       = BIFROST_CAP_MAX_GX_WORDS;
    st->gxw.len       = 0u;
    st->gxw.pack_idx  = 0u;
    st->gxw.pack_slot = 4u;
    st->port_need     = 0u;
    st->port_have     = 0u;
    st->raw_pack_pending = 0u;
}

static inline void cap_gxw_flush(BifrostCapState *st) {
    st->gxw.pack_slot = 4u;
}

static void cap_gxw_cmd(BifrostCapState *st, uint8_t cmd, const uint32_t *params, uint32_t count) {
    BifrostGxWriter *w = &st->gxw;
    if (w->pack_slot >= 4u) {
        if (w->len + 1u + count > w->cap) {
            st->dbg_gx_overflows++;
            return;
        }
        w->pack_idx = w->len;
        w->buf[w->len++] = 0u;
        w->pack_slot = 0u;
    } else {
        if (w->len + count > w->cap) {
            st->dbg_gx_overflows++;
            return;
        }
    }
    w->buf[w->pack_idx] |= ((uint32_t)cmd) << (w->pack_slot * 8u);
    w->pack_slot++;
    for (uint32_t i = 0u; i < count; i++) {
        w->buf[w->len++] = params[i];
    }
    if (cmd == GX_CMD_BEGIN_VTXS) {
        st->has_geometry = 1u;
    }
}

static void cap_append_raw_words(BifrostCapState *st, const uint32_t *src, uint32_t count) {
    cap_gxw_flush(st);
    uint32_t avail = (st->gxw.len < st->gxw.cap) ? (st->gxw.cap - st->gxw.len) : 0u;
    if (count > avail) {
        st->dbg_gx_overflows++;
        return;
    }
    memcpy(&st->gx_words[st->gxw.len], src, (size_t)count * 4u);
    st->gxw.len += count;
}

/* Fast O(1) word-sampled DL hash (head 8 + mid 4 + tail 4 words + byte length) */
static uint32_t fast_dl_hash(const void *data, uint32_t len) {
    uint32_t h = 2166136261u ^ len;
    if ((((uintptr_t)data) & 3u) == 0u && len >= 4u) {
        const uint32_t *w = (const uint32_t *)data;
        uint32_t wc = len >> 2u;
        uint32_t head = (wc < 8u) ? wc : 8u;
        for (uint32_t i = 0u; i < head; i++) {
            h = (h ^ w[i]) * 16777619u;
        }
        if (wc > 16u) {
            uint32_t mid = wc >> 1u;
            for (uint32_t i = 0u; i < 4u; i++) {
                h = (h ^ w[mid - 2u + i]) * 16777619u;
            }
        }
        if (wc > 8u) {
            uint32_t tail_start = (wc > 12u) ? (wc - 4u) : 8u;
            for (uint32_t i = tail_start; i < wc; i++) {
                h = (h ^ w[i]) * 16777619u;
            }
        }
    }
    return h;
}

static uint32_t cap_find_or_alloc_dl_slot(
    BifrostCapState *st,
    uint32_t src_addr,
    uint32_t sz,
    int *out_exact_match
) {
    uint32_t start = ((src_addr >> 4u) ^ (src_addr >> 12u)) & (BIFROST_DL_MAX_SLOTS - 1u);
    uint32_t first_free = BIFROST_DL_MAX_SLOTS;

    /* Fast probe near hash home slot */
    for (uint32_t p = 0u; p < 16u; p++) {
        uint32_t idx = (start + p) & (BIFROST_DL_MAX_SLOTS - 1u);
        const BifrostCapDlEntry *e = &st->dl_slots[idx];
        if (e->state != BIFROST_CAP_DL_FREE) {
            if (e->src_addr == src_addr && e->byte_len == sz) {
                *out_exact_match = 1;
                return idx;
            }
        } else if (first_free == BIFROST_DL_MAX_SLOTS) {
            first_free = idx;
        }
    }

    /* Full table scan for exact match, free slot, or global LRU victim */
    uint32_t lru_idx = BIFROST_DL_MAX_SLOTS;
    uint32_t lru_frame = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < BIFROST_DL_MAX_SLOTS; i++) {
        const BifrostCapDlEntry *e = &st->dl_slots[i];
        if (e->state == BIFROST_CAP_DL_FREE) {
            if (first_free == BIFROST_DL_MAX_SLOTS) {
                first_free = i;
            }
            continue;
        }
        if (e->src_addr == src_addr && e->byte_len == sz) {
            *out_exact_match = 1;
            return i;
        }
        if (e->last_used_frame != st->frame_id &&
            e->state != BIFROST_CAP_DL_PENDING &&
            e->last_used_frame < lru_frame) {
            lru_frame = e->last_used_frame;
            lru_idx = i;
        }
    }

    *out_exact_match = 0;
    if (first_free < BIFROST_DL_MAX_SLOTS) {
        return first_free;
    }
    return lru_idx;
}

static uint32_t cap_count_pending_dls(const BifrostCapState *st, uint32_t *out_bytes) {
    uint32_t cnt = 0u;
    uint32_t bytes = 0u;
    for (uint32_t i = 0u; i < BIFROST_DL_MAX_SLOTS; i++) {
        const BifrostCapDlEntry *e = &st->dl_slots[i];
        if (e->state == BIFROST_CAP_DL_PENDING) {
            cnt++;
            if (e->tx_offset < e->byte_len) {
                bytes += (uint32_t)sizeof(BifrostDlDefHeader) + (e->byte_len - e->tx_offset);
            }
        }
    }
    if (out_bytes) *out_bytes = bytes;
    return cnt;
}

static size_t cap_emit_pending_dls(BifrostCapState *st, uint8_t *dst, size_t cap, uint32_t *out_remaining) {
    size_t out_off = 0u;
    uint32_t rem = 0u;

    for (uint32_t i = 0u; i < BIFROST_DL_MAX_SLOTS; i++) {
        BifrostCapDlEntry *e = &st->dl_slots[i];
        if (e->state != BIFROST_CAP_DL_PENDING) {
            continue;
        }
        while (e->tx_offset < e->byte_len) {
            if (out_off + sizeof(BifrostDlDefHeader) + 4u > cap) {
                rem++;
                break;
            }
            uint32_t left = e->byte_len - e->tx_offset;
            uint32_t avail = (uint32_t)(cap - out_off - sizeof(BifrostDlDefHeader));
            uint32_t chunk = (left < avail) ? left : avail;
            chunk &= ~3u;
            if (chunk < 4u) {
                rem++;
                break;
            }
            if (chunk > 65500u) {
                chunk = 65500u;
            }

            BifrostDlDefHeader hdr;
            hdr.dl_id        = (uint16_t)i;
            hdr.flags        = 0u;
            hdr.total_bytes  = e->byte_len;
            hdr.chunk_offset = e->tx_offset;
            hdr.chunk_bytes  = (uint16_t)chunk;
            hdr.reserved     = 0u;

            memcpy(dst + out_off, &hdr, sizeof(hdr));
            memcpy(dst + out_off + sizeof(hdr), st->dl_stage_buf + e->stage_off + e->tx_offset, chunk);
            out_off += sizeof(hdr) + chunk;
            e->tx_offset += chunk;
            st->dbg_dl_bytes_sent += (uint32_t)sizeof(hdr) + chunk;

            if (e->tx_offset >= e->byte_len) {
                e->state = BIFROST_CAP_DL_SYNCED;
            }
        }
    }

    if (out_remaining) *out_remaining = rem;
    return out_off;
}

static size_t cap_emit_trickle_dl(BifrostCapState *st, uint8_t *dst, size_t cap) {
    if (cap < sizeof(BifrostDlDefHeader) + 24u) {
        return 0u;
    }
    for (uint32_t step = 0u; step < BIFROST_DL_MAX_SLOTS; step++) {
        uint32_t idx = (st->dl_trickle_cursor + step) & (BIFROST_DL_MAX_SLOTS - 1u);
        const BifrostCapDlEntry *e = &st->dl_slots[idx];
        if (e->state != BIFROST_CAP_DL_SYNCED) continue;
        if (e->byte_len > BIFROST_DL_MAX_BYTES) continue;
        if ((uint32_t)(st->frame_id - e->last_used_frame) > 60u) continue;
        if (sizeof(BifrostDlDefHeader) + e->byte_len > cap) continue;
        if (fast_dl_hash((const void *)(uintptr_t)e->src_addr, e->byte_len) != e->hash) {
            continue;
        }

        BifrostDlDefHeader hdr;
        hdr.dl_id        = (uint16_t)idx;
        hdr.flags        = 0u;
        hdr.total_bytes  = e->byte_len;
        hdr.chunk_offset = 0u;
        hdr.chunk_bytes  = (uint16_t)e->byte_len;
        hdr.reserved     = 0u;

        memcpy(dst, &hdr, sizeof(hdr));
        memcpy(dst + sizeof(hdr), (const void *)(uintptr_t)e->src_addr, e->byte_len);
        st->dl_trickle_cursor = (idx + 1u) & (BIFROST_DL_MAX_SLOTS - 1u);
        st->dbg_dl_bytes_sent += (uint32_t)sizeof(hdr) + e->byte_len;
        return sizeof(hdr) + e->byte_len;
    }
    return 0u;
}

static size_t cap_emit_trickle_tex_block(
    uint8_t *dst,
    size_t cap,
    uint8_t bank,
    const uint8_t *live,
    uint32_t *cursor,
    uint32_t max_blocks
) {
    const size_t chunk_sz = sizeof(BifrostTexDeltaChunk) + BIFROST_TEX_BLOCK_SIZE;
    if (cap < chunk_sz || max_blocks == 0u) {
        return 0u;
    }
    uint32_t start = *cursor;
    if (start >= max_blocks) {
        start = 0u;
    }
    for (uint32_t step = 0u; step < max_blocks; step++) {
        uint32_t idx = start + step;
        if (idx >= max_blocks) {
            idx -= max_blocks;
        }
        uint32_t byte_off = idx * BIFROST_TEX_BLOCK_SIZE;
        const uint32_t *l32 = (const uint32_t *)(live + byte_off);
        uint32_t nonzero = 0u;
        for (uint32_t i = 0u; i < (BIFROST_TEX_BLOCK_SIZE / 4u); i++) {
            nonzero |= l32[i];
        }
        if (nonzero == 0u) {
            continue;
        }
        BifrostTexDeltaChunk *ch = (BifrostTexDeltaChunk *)dst;
        ch->dst_offset = byte_off;
        ch->byte_len   = (uint16_t)BIFROST_TEX_BLOCK_SIZE;
        ch->bank       = bank;
        ch->flags      = 0u;
        memcpy(dst + sizeof(BifrostTexDeltaChunk), live + byte_off, BIFROST_TEX_BLOCK_SIZE);
        uint32_t next = idx + 1u;
        if (next >= max_blocks) {
            next = 0u;
        }
        *cursor = next;
        return chunk_sz;
    }
    return 0u;
}

static void wait_vcount_range(uint32_t lo, uint32_t hi) {
    for (uint32_t guard = 0u; guard < 600000u; guard++) {
        uint32_t v = (uint32_t)REG_VCOUNT;
        if (v >= lo && v <= hi) {
            return;
        }
    }
}

static void force_fb0_output(void) {
    REG_MASTER_BRIGHT_A = 0u;
    REG_VRAMCNT_A = VRAM_A_LCD_VAL;
    REG_DISPCNT_A = (REG_DISPCNT_A & ~(DISPCNT_MODE_MASK | DISPCNT_FORCED_BLANK)) | DISPCNT_MODE_FB0;
}

static void publish_vram_stage(const uint16_t *stage, uint32_t total_px, int clear_tail) {
    uint32_t copy_words = (total_px * 2u + 3u) >> 2u;
    if (copy_words > (BIFROST_VRAM_PIXELS / 2u)) {
        copy_words = BIFROST_VRAM_PIXELS / 2u;
    }
    const uint32_t *src32 = (const uint32_t *)stage;
    volatile uint32_t *dst32 = VRAM_A_LCD_PTR;

    REG_VRAMCNT_A = VRAM_A_LCD_VAL;
    /* Invalidate sync bar pixel 0 first so LGYFB1 never sees a half-written frame */
    ((volatile uint16_t *)0x06800000u)[0] = 0x0000u;
    __asm__ volatile("" ::: "memory");

    uint32_t i = 4u;
    while (i + 4u <= copy_words) {
        uint32_t v0 = src32[i + 0u];
        uint32_t v1 = src32[i + 1u];
        uint32_t v2 = src32[i + 2u];
        uint32_t v3 = src32[i + 3u];
        dst32[i + 0u] = v0;
        dst32[i + 1u] = v1;
        dst32[i + 2u] = v2;
        dst32[i + 3u] = v3;
        i += 4u;
    }
    while (i < copy_words) {
        dst32[i] = src32[i];
        i++;
    }
    if (clear_tail) {
        for (uint32_t j = copy_words; j < (BIFROST_VRAM_PIXELS / 2u); j++) {
            dst32[j] = 0u;
        }
    }
    __asm__ volatile("" ::: "memory");
    /* Publish 8-pixel sync bar LAST (pixel 0 committed very last) */
    dst32[3] = src32[3];
    dst32[2] = src32[2];
    dst32[1] = src32[1];
    dst32[0] = src32[0];
    force_fb0_output();
}

static inline void mark_dirty_range(uint32_t *mask_words, uint32_t max_blocks, uint32_t off, uint32_t len) {
    if (len == 0u || off >= max_blocks * BIFROST_TEX_BLOCK_SIZE) return;
    uint32_t b0 = off >> 12u;
    uint32_t b1 = (off + len - 1u) >> 12u;
    if (b1 >= max_blocks) b1 = max_blocks - 1u;
    for (uint32_t b = b0; b <= b1; b++) {
        mask_words[b >> 5u] |= (1u << (b & 31u));
    }
}

static inline uint32_t popcount32(uint32_t x) {
    x = x - ((x >> 1u) & 0x55555555u);
    x = (x & 0x33333333u) + ((x >> 2u) & 0x33333333u);
    return (((x + (x >> 4u)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24u;
}

static uint32_t count_dirty_blocks(const BifrostCapState *st) {
    return popcount32(st->pltt_dirty_mask) +
           popcount32(st->tex_dirty_mask[0]) +
           popcount32(st->tex_dirty_mask[1]) +
           popcount32(st->tex_dirty_mask[2]) +
           popcount32(st->tex_dirty_mask[3]);
}

/* Emits dirty 4 KB blocks from mask into out_delta, updating shadow & clearing bits. */
static size_t cap_emit_dirty_blocks(
    uint8_t *out_delta,
    size_t cap,
    uint8_t bank,
    const uint8_t *live,
    uint8_t *shadow,
    uint32_t *mask_words,
    uint32_t max_blocks
) {
    size_t out_off = 0u;
    for (uint32_t b = 0u; b < max_blocks; b++) {
        uint32_t wi = b >> 5u;
        uint32_t bit = 1u << (b & 31u);
        if ((mask_words[wi] & bit) == 0u) {
            continue;
        }
        uint32_t byte_off = b * BIFROST_TEX_BLOCK_SIZE;
        const uint32_t *l32 = (const uint32_t *)(live + byte_off);
        uint32_t *s32 = (uint32_t *)(shadow + byte_off);

        uint32_t diff = 0u;
        uint32_t nonzero = 0u;
        for (uint32_t i = 0u; i < (BIFROST_TEX_BLOCK_SIZE / 4u); i++) {
            uint32_t lv = l32[i];
            diff |= (lv ^ s32[i]);
            nonzero |= lv;
        }
        if (diff == 0u) {
            mask_words[wi] &= ~bit;
            continue;
        }
        if (nonzero == 0u) {
            if (out_off + sizeof(BifrostTexDeltaChunk) > cap) {
                break;
            }
            BifrostTexDeltaChunk *ch = (BifrostTexDeltaChunk *)(out_delta + out_off);
            ch->dst_offset = byte_off;
            ch->byte_len   = (uint16_t)BIFROST_TEX_BLOCK_SIZE;
            ch->bank       = bank;
            ch->flags      = BIFROST_TEX_DELTA_FLAG_CLEAR;
            out_off += sizeof(BifrostTexDeltaChunk);
            memset(shadow + byte_off, 0, BIFROST_TEX_BLOCK_SIZE);
            mask_words[wi] &= ~bit;
        } else {
            size_t chunk_sz = sizeof(BifrostTexDeltaChunk) + BIFROST_TEX_BLOCK_SIZE;
            if (out_off + chunk_sz > cap) {
                break;
            }
            BifrostTexDeltaChunk *ch = (BifrostTexDeltaChunk *)(out_delta + out_off);
            ch->dst_offset = byte_off;
            ch->byte_len   = (uint16_t)BIFROST_TEX_BLOCK_SIZE;
            ch->bank       = bank;
            ch->flags      = 0u;
            memcpy(out_delta + out_off + sizeof(BifrostTexDeltaChunk), live + byte_off, BIFROST_TEX_BLOCK_SIZE);
            memcpy(shadow + byte_off, live + byte_off, BIFROST_TEX_BLOCK_SIZE);
            out_off += chunk_sz;
            mask_words[wi] &= ~bit;
        }
    }
    return out_off;
}

static inline int pack_has_begin_vtxs(uint32_t op_word) {
    return ((op_word & 0xFFu) == GX_CMD_BEGIN_VTXS) ||
           (((op_word >> 8u)  & 0xFFu) == GX_CMD_BEGIN_VTXS) ||
           (((op_word >> 16u) & 0xFFu) == GX_CMD_BEGIN_VTXS) ||
           (((op_word >> 24u) & 0xFFu) == GX_CMD_BEGIN_VTXS);
}

void bifrost_cap_init(void) {
    BifrostCapState *st = BIFROST_CAP_STATE;
    memset(st, 0, sizeof(*st));
    cap_gxw_init(st);
}

typedef void (*fn_send_dl_t)(const void *, uint32_t);
typedef void (*fn_buf_op_n_t)(uint32_t, const uint32_t *, uint32_t);
typedef void (*fn_cpu_send32_t)(const void *, volatile void *, uint32_t);
typedef void (*fn_load_tex_t)(const void *, uint32_t, uint32_t);
typedef void (*fn_void_t)(void);

void bifrost_hook_g3d_send_dl(const void *src, uint32_t sz) {
    BifrostCapState *st = BIFROST_CAP_STATE;
    const BifrostCapConfig *cfg = BIFROST_CAP_CFG;
    fn_send_dl_t orig = (fn_send_dl_t)(uintptr_t)cfg->orig_g3d_send_dl;

    if (!st->in_hook && src != NULL && sz >= 4u) {
        st->in_hook = 1u;
        st->dbg_dl_calls++;
        uintptr_t addr = (uintptr_t)src;
        int cacheable = (sz >= 24u && sz <= BIFROST_DL_MAX_BYTES &&
                         ((addr & 3u) == 0u) && ((sz & 3u) == 0u) &&
                         ((addr >> 20u) != 0x027u)); /* Never cache DTCM stack buffers */

        if (cacheable) {
            uint32_t h = fast_dl_hash(src, sz);
            int exact = 0;
            uint32_t slot_id = cap_find_or_alloc_dl_slot(st, (uint32_t)addr, sz, &exact);

            if (slot_id < BIFROST_DL_MAX_SLOTS) {
                BifrostCapDlEntry *e = &st->dl_slots[slot_id];
                if (exact && e->state != BIFROST_CAP_DL_FREE && e->hash == h) {
                    st->dbg_dl_hits++;
                    e->last_used_frame = st->frame_id;
                    cap_gxw_cmd(st, GX_CMD_BIFROST_CALL_DL, &slot_id, 1u);
                    st->has_geometry = 1u;
                    if (orig) orig(src, sz);
                    st->in_hook = 0u;
                    return;
                }
                if (st->dl_stage_used + sz <= BIFROST_CAP_DL_STAGE_BYTES) {
                    st->dbg_dl_misses++;
                    uint32_t soff = st->dl_stage_used;
                    memcpy(st->dl_stage_buf + soff, src, sz);
                    st->dl_stage_used = soff + sz;

                    e->src_addr        = (uint32_t)addr;
                    e->byte_len        = sz;
                    e->hash            = h;
                    e->last_used_frame = st->frame_id;
                    e->stage_off       = soff;
                    e->tx_offset       = 0u;
                    e->state           = BIFROST_CAP_DL_PENDING;

                    cap_gxw_cmd(st, GX_CMD_BIFROST_CALL_DL, &slot_id, 1u);
                    st->has_geometry = 1u;
                    if (orig) orig(src, sz);
                    st->in_hook = 0u;
                    return;
                }
            }
        }

        cap_append_raw_words(st, (const uint32_t *)src, sz >> 2u);
        st->has_geometry = 1u;
        if (orig) orig(src, sz);
        st->in_hook = 0u;
        return;
    }
    if (orig) orig(src, sz);
}

void bifrost_hook_g3d_buffer_op_n(uint32_t op, const uint32_t *args, uint32_t num) {
    BifrostCapState *st = BIFROST_CAP_STATE;
    const BifrostCapConfig *cfg = BIFROST_CAP_CFG;
    fn_buf_op_n_t orig = (fn_buf_op_n_t)(uintptr_t)cfg->orig_g3d_buffer_op_n;

    if (!st->in_hook) {
        st->in_hook = 1u;
        if (num <= 64u && (args != NULL || num == 0u)) {
            cap_gxw_flush(st);
            if (st->gxw.len + 1u + num <= st->gxw.cap) {
                st->gx_words[st->gxw.len++] = op;
                for (uint32_t i = 0u; i < num; i++) {
                    st->gx_words[st->gxw.len++] = args[i];
                }
            } else {
                st->dbg_gx_overflows++;
            }
            if (pack_has_begin_vtxs(op)) {
                st->has_geometry = 1u;
            }
        }
        if (orig) orig(op, args, num);
        st->in_hook = 0u;
        return;
    }
    if (orig) orig(op, args, num);
}

void bifrost_hook_mi_cpu_send32(const void *src, volatile void *dst, uint32_t sz) {
    BifrostCapState *st = BIFROST_CAP_STATE;
    if (!st->in_hook && (uintptr_t)dst == 0x04000400u && src != NULL && sz >= 4u) {
        cap_append_raw_words(st, (const uint32_t *)src, sz >> 2u);
        st->has_geometry = 1u;
    }

    /* Execute word-copy directly (matches NitroSDK MI_CpuSend32 exactly) */
    const uint32_t *s = (const uint32_t *)src;
    volatile uint32_t *d = (volatile uint32_t *)dst;
    uint32_t words = sz >> 2u;
    while (words-- > 0u) {
        *d = *s++;
    }
}

void bifrost_hook_gx_load_tex(const void *src, uint32_t dst_slot_addr, uint32_t sz) {
    BifrostCapState *st = BIFROST_CAP_STATE;
    const BifrostCapConfig *cfg = BIFROST_CAP_CFG;
    fn_load_tex_t orig = (fn_load_tex_t)(uintptr_t)cfg->orig_gx_load_tex;

    if (src != NULL && sz > 0u && dst_slot_addr < BIFROST_TEX_VRAM_SIZE) {
        uint32_t copy_len = sz;
        if (dst_slot_addr + copy_len > BIFROST_TEX_VRAM_SIZE) {
            copy_len = BIFROST_TEX_VRAM_SIZE - dst_slot_addr;
        }
        memcpy(&st->tex_live[dst_slot_addr], src, copy_len);
        mark_dirty_range(st->tex_dirty_mask, BIFROST_TEX_VRAM_BLOCKS, dst_slot_addr, copy_len);
        st->dbg_tex_loads++;
    }

    if (orig) orig(src, dst_slot_addr, sz);
}

void bifrost_hook_gx_load_tex_pltt(const void *src, uint32_t dst_slot_addr, uint32_t sz) {
    BifrostCapState *st = BIFROST_CAP_STATE;
    const BifrostCapConfig *cfg = BIFROST_CAP_CFG;
    fn_load_tex_t orig = (fn_load_tex_t)(uintptr_t)cfg->orig_gx_load_tex_pltt;

    if (src != NULL && sz > 0u && dst_slot_addr < BIFROST_PLTT_VRAM_SIZE) {
        uint32_t copy_len = sz;
        if (dst_slot_addr + copy_len > BIFROST_PLTT_VRAM_SIZE) {
            copy_len = BIFROST_PLTT_VRAM_SIZE - dst_slot_addr;
        }
        memcpy(&st->pltt_live[dst_slot_addr], src, copy_len);
        mark_dirty_range(&st->pltt_dirty_mask, BIFROST_PLTT_VRAM_BLOCKS, dst_slot_addr, copy_len);
        st->dbg_pltt_loads++;
    }

    if (orig) orig(src, dst_slot_addr, sz);
}

void bifrost_hook_gx_end_load_tex(void) {
    BifrostCapState *st = BIFROST_CAP_STATE;
    const BifrostCapConfig *cfg = BIFROST_CAP_CFG;
    fn_void_t orig = (fn_void_t)(uintptr_t)cfg->orig_gx_end_load_tex;

    if (orig) orig();

    /* Preserve VRAM_A as LCDC while MODE_FB0 streaming is active */
    if (st->streaming_active) {
        REG_VRAMCNT_A = VRAM_A_LCD_VAL;
    }
}

void bifrost_hook_g3_mtx_helper(const uint32_t *mtx, uint32_t cmd, uint32_t word_cnt) {
    BifrostCapState *st = BIFROST_CAP_STATE;
    if (!st->in_hook && mtx != NULL && word_cnt <= 16u) {
        cap_gxw_cmd(st, (uint8_t)cmd, mtx, word_cnt);
    }
    REG_GXFIFO = cmd;
    for (uint32_t i = 0u; i < word_cnt; i++) {
        REG_GXFIFO = mtx[i];
    }
}

void bifrost_cap_on_swap_buffers(uint32_t swap_flags) {
    BifrostCapState *st = BIFROST_CAP_STATE;
    const BifrostCapConfig *cfg = BIFROST_CAP_CFG;
    st->dbg_swaps++;

    cap_gxw_cmd(st, GX_CMD_SWAP_BUFFERS, &swap_flags, 1u);
    cap_gxw_flush(st);

    uint32_t gx_bytes = st->gxw.len * 4u;
    if (gx_bytes > BIFROST_CAP_MAX_GX_WORDS * 4u) {
        gx_bytes = BIFROST_CAP_MAX_GX_WORDS * 4u;
    }

    uint32_t dirty_blocks = count_dirty_blocks(st);
    uint32_t pending_dl_bytes = 0u;
    uint32_t pending_dl_count = cap_count_pending_dls(st, &pending_dl_bytes);

    /* Pure 2D screen with no geometry, dirty textures, or pending DLs -> restore native display */
    if (!st->has_geometry && dirty_blocks == 0u && pending_dl_count == 0u) {
        if (st->streaming_active) {
            REG_VRAMCNT_A       = (uint8_t)st->saved_vramcnt_a;
            REG_DISPCNT_A       = st->saved_dispcnt_a;
            REG_MASTER_BRIGHT_A = (uint16_t)st->saved_master_bright_a;
            st->streaming_active = 0u;
            st->last_tx_rows     = 0u;
        }
        cap_gxw_init(st);
        return;
    }

    /*
     * Assemble BIFROST_PKT_BUNDLE (priority scheduling):
     *   1. Palette-first TEX_DELTA burst when >= 4 dirty 4 KB blocks are queued.
     *   2. Pending BIFROST_PKT_DL_DEF definitions (burst if they wouldn't fit
     *      alongside GXFIFO; inline in the same bundle for 0-frame latency otherwise).
     *   3. Steady state: trickle 1 recently used DL every 8th frame when GXFIFO
     *      is small (< 20 KB), else zero-copy BIFROST_PKT_GXFIFO (0x01) fast path.
     */
    size_t boff = 0u;
    int tex_burst = (dirty_blocks >= 4u);
    int dl_burst  = 0;
    uint32_t tex_cap = 0u;
    if (tex_burst) {
        tex_cap = BIFROST_BUNDLE_MAX_PAYLOAD - 16u;
    } else if (dirty_blocks > 0u) {
        if (pending_dl_count == 0u && gx_bytes + 64u < BIFROST_BUNDLE_MAX_PAYLOAD) {
            tex_cap = BIFROST_BUNDLE_MAX_PAYLOAD - gx_bytes - 64u;
        } else {
            tex_cap = BIFROST_BUNDLE_MAX_PAYLOAD - 64u;
        }
    }

    uint32_t total_tex_bytes = 0u;

    /* 1. Palettes FIRST so paletted textures never sample all-zero black */
    if (st->pltt_dirty_mask != 0u && tex_cap >= sizeof(BifrostTexDeltaChunk) &&
        boff + sizeof(BifrostSubPacketHeader) + tex_cap <= sizeof(st->bundle_buf)) {
        uint8_t *dst = st->bundle_buf + boff + sizeof(BifrostSubPacketHeader);
        size_t dlen = cap_emit_dirty_blocks(
            dst, tex_cap, BIFROST_TEX_BANK_PLTT,
            st->pltt_live, st->pltt_shadow,
            &st->pltt_dirty_mask, BIFROST_PLTT_VRAM_BLOCKS
        );
        if (dlen > 0u) {
            size_t padded = (dlen + 3u) & ~3u;
            for (size_t i = dlen; i < padded; i++) dst[i] = 0u;
            BifrostSubPacketHeader *sh = (BifrostSubPacketHeader *)(st->bundle_buf + boff);
            sh->pkt_type = BIFROST_PKT_TEX_DELTA;
            sh->flags    = 0u;
            sh->len      = (uint16_t)dlen;
            boff += sizeof(BifrostSubPacketHeader) + padded;
            total_tex_bytes += (uint32_t)dlen;
            if (padded + 4u <= tex_cap) tex_cap -= (uint32_t)(padded + 4u);
            else tex_cap = 0u;
        }
    }

    /* 2. Texture VRAM blocks */
    if ((st->tex_dirty_mask[0] | st->tex_dirty_mask[1] |
         st->tex_dirty_mask[2] | st->tex_dirty_mask[3]) != 0u &&
        tex_cap >= sizeof(BifrostTexDeltaChunk) &&
        boff + sizeof(BifrostSubPacketHeader) + tex_cap <= sizeof(st->bundle_buf)) {
        uint8_t *dst = st->bundle_buf + boff + sizeof(BifrostSubPacketHeader);
        size_t dlen = cap_emit_dirty_blocks(
            dst, tex_cap, BIFROST_TEX_BANK_VRAM,
            st->tex_live, st->tex_shadow,
            st->tex_dirty_mask, BIFROST_TEX_VRAM_BLOCKS
        );
        if (dlen > 0u) {
            size_t padded = (dlen + 3u) & ~3u;
            for (size_t i = dlen; i < padded; i++) dst[i] = 0u;
            BifrostSubPacketHeader *sh = (BifrostSubPacketHeader *)(st->bundle_buf + boff);
            sh->pkt_type = BIFROST_PKT_TEX_DELTA;
            sh->flags    = 0u;
            sh->len      = (uint16_t)dlen;
            boff += sizeof(BifrostSubPacketHeader) + padded;
            total_tex_bytes += (uint32_t)dlen;
        }
    }

    /* 3. Pending cached display-list definitions (BIFROST_PKT_DL_DEF) */
    if (!tex_burst && pending_dl_count > 0u) {
        dl_burst = (boff + sizeof(BifrostSubPacketHeader) + pending_dl_bytes + gx_bytes + 64u >
                    BIFROST_BUNDLE_MAX_PAYLOAD);
        size_t dl_budget = 0u;
        if (dl_burst) {
            if (boff + sizeof(BifrostSubPacketHeader) + 20u <= BIFROST_BUNDLE_MAX_PAYLOAD) {
                dl_budget = BIFROST_BUNDLE_MAX_PAYLOAD - boff - sizeof(BifrostSubPacketHeader);
            }
        } else {
            if (boff + sizeof(BifrostSubPacketHeader) + gx_bytes + 32u <= BIFROST_BUNDLE_MAX_PAYLOAD) {
                dl_budget = BIFROST_BUNDLE_MAX_PAYLOAD - boff - gx_bytes - 32u;
            }
        }
        if (dl_budget >= sizeof(BifrostDlDefHeader) + 4u &&
            boff + sizeof(BifrostSubPacketHeader) + dl_budget <= sizeof(st->bundle_buf)) {
            uint8_t *dst = st->bundle_buf + boff + sizeof(BifrostSubPacketHeader);
            uint32_t rem_dls = 0u;
            size_t dl_len = cap_emit_pending_dls(st, dst, dl_budget, &rem_dls);
            if (dl_len > 0u) {
                size_t padded = (dl_len + 3u) & ~3u;
                for (size_t i = dl_len; i < padded; i++) dst[i] = 0u;
                BifrostSubPacketHeader *sh = (BifrostSubPacketHeader *)(st->bundle_buf + boff);
                sh->pkt_type = BIFROST_PKT_DL_DEF;
                sh->flags    = 0u;
                sh->len      = (uint16_t)dl_len;
                boff += sizeof(BifrostSubPacketHeader) + padded;
            }
            if (rem_dls == 0u) {
                st->dl_stage_used = 0u;
            }
        }
    } else if (!tex_burst && boff == 0u && gx_bytes < 20000u) {
        /* 3b. Steady-state rotating trickle: DL -> Palette 4KB -> Texture 4KB -> fast GXFIFO */
        uint32_t phase = st->frame_id & 3u;
        size_t budget = BIFROST_BUNDLE_MAX_PAYLOAD - gx_bytes - 64u;
        if (phase == 0u &&
            budget >= sizeof(BifrostDlDefHeader) + 24u &&
            sizeof(BifrostSubPacketHeader) + budget <= sizeof(st->bundle_buf)) {
            uint8_t *dst = st->bundle_buf + sizeof(BifrostSubPacketHeader);
            size_t dl_len = cap_emit_trickle_dl(st, dst, budget);
            if (dl_len > 0u) {
                size_t padded = (dl_len + 3u) & ~3u;
                for (size_t i = dl_len; i < padded; i++) dst[i] = 0u;
                BifrostSubPacketHeader *sh = (BifrostSubPacketHeader *)st->bundle_buf;
                sh->pkt_type = BIFROST_PKT_DL_DEF;
                sh->flags    = 0u;
                sh->len      = (uint16_t)dl_len;
                boff = sizeof(BifrostSubPacketHeader) + padded;
            }
        } else if ((phase == 1u || phase == 2u) &&
                   budget >= sizeof(BifrostTexDeltaChunk) + BIFROST_TEX_BLOCK_SIZE &&
                   sizeof(BifrostSubPacketHeader) + budget <= sizeof(st->bundle_buf)) {
            uint8_t *dst = st->bundle_buf + sizeof(BifrostSubPacketHeader);
            size_t tlen = (phase == 1u)
                ? cap_emit_trickle_tex_block(
                    dst, budget, BIFROST_TEX_BANK_PLTT,
                    st->pltt_live, &st->pltt_trickle_cursor, BIFROST_PLTT_VRAM_BLOCKS
                  )
                : cap_emit_trickle_tex_block(
                    dst, budget, BIFROST_TEX_BANK_VRAM,
                    st->tex_live, &st->tex_trickle_cursor, BIFROST_TEX_VRAM_BLOCKS
                  );
            if (tlen > 0u) {
                size_t padded = (tlen + 3u) & ~3u;
                for (size_t i = tlen; i < padded; i++) dst[i] = 0u;
                BifrostSubPacketHeader *sh = (BifrostSubPacketHeader *)st->bundle_buf;
                sh->pkt_type = BIFROST_PKT_TEX_DELTA;
                sh->flags    = 0u;
                sh->len      = (uint16_t)tlen;
                boff = sizeof(BifrostSubPacketHeader) + padded;
                total_tex_bytes += (uint32_t)tlen;
            }
        }
    }

    /* 4. GXFIFO geometry (skip during texture or DL burst so pc_previewer holds last frame) */
    uint8_t tx_pkt_type = BIFROST_PKT_BUNDLE;
    const void *tx_ptr = st->bundle_buf;
    uint32_t tx_len = (uint32_t)boff;

    if (!tex_burst && !dl_burst && st->has_geometry && gx_bytes > 0u) {
        if (boff == 0u && gx_bytes <= 65535u) {
            /* Zero-copy fast path: encode directly from gx_words, skipping bundle_buf memcpy */
            tx_pkt_type = BIFROST_PKT_GXFIFO;
            tx_ptr      = st->gx_words;
            tx_len      = gx_bytes;
        } else {
            size_t new_off = bifrost_bundle_append(
                st->bundle_buf, sizeof(st->bundle_buf), boff,
                BIFROST_PKT_GXFIFO, 0u,
                st->gx_words, (uint16_t)gx_bytes
            );
            if (new_off > 0u) {
                boff = new_off;
                tx_len = (uint32_t)boff;
            }
        }
    }

    if (tx_len > 0u && tx_len <= 65535u) {
        uint16_t flags = (uint16_t)(BIFROST_FLAG_FRAME_END |
            ((cfg->flags & BIFROST_CAP_CFG_FLAG_WIDE)
                ? BIFROST_FLAG_WIDESCREEN_15_9
                : BIFROST_FLAG_PILLARBOX_4_3) |
            ((cfg->flags & BIFROST_CAP_CFG_FLAG_DIAG)
                ? (BIFROST_FLAG_DIAG_GATE_EN | (3u << BIFROST_FLAG_DIAG_GATE_SHIFT))
                : 0u));

        int first_stream_frame = !st->streaming_active;
        if (first_stream_frame) {
            st->saved_dispcnt_a       = REG_DISPCNT_A;
            st->saved_vramcnt_a       = REG_VRAMCNT_A;
            st->saved_master_bright_a = REG_MASTER_BRIGHT_A;
            st->streaming_active      = 1u;
        }

        /* Encode into cached RAM staging buffer (never touch live VRAM_A mid-scanout!) */
        BifrostStatus rc = bifrost_encode_vram_frame(
            st->vram_stage,
            tx_pkt_type,
            flags,
            st->frame_id++,
            tx_ptr,
            (uint16_t)tx_len
        );

        if (rc == BIFROST_OK) {
            uint32_t total_px = BIFROST_SYNC_PIXELS +
                (((16u + tx_len) * 8u + 14u) / 15u);
            uint32_t curr_rows = (total_px + 255u) >> 8u;
            int is_stateful_burst = (tex_burst || dl_burst || first_stream_frame);
            uint32_t safe_row = ((st->last_tx_rows > curr_rows) ? st->last_tx_rows : curr_rows) + 4u;

            if (is_stateful_burst ||
                safe_row >= 190u ||
                REG_MASTER_BRIGHT_A != 0u ||
                (REG_DISPCNT_A & DISPCNT_FORCED_BLANK) != 0u) {
                wait_vcount_range(195u, 240u); /* VBlank after MKDS's VBlank IRQ */
            } else {
                wait_vcount_range(safe_row, 252u); /* Instant whenever already past safe_row */
            }

            publish_vram_stage(st->vram_stage, total_px, first_stream_frame);
            st->last_tx_rows = curr_rows;

            if (tex_burst || dl_burst) {
                /* Hold burst frame across a 2nd VBlank so ~56 Hz TwlBg never skips it */
                wait_vcount_range(0u, 191u);
                wait_vcount_range(195u, 240u);
                force_fb0_output();
            }

            st->dbg_packets_sent++;
            st->dbg_last_gx_bytes     = gx_bytes;
            st->dbg_last_bundle_bytes = tx_len;
            st->dbg_last_tex_bytes    = total_tex_bytes;
        }
    }

    cap_gxw_init(st);
    st->has_geometry  = 0u;
}

void bifrost_hook_port_write(uint32_t reg_addr, uint32_t val) {
    BifrostCapState *st = BIFROST_CAP_STATE;

    /* Always perform the original hardware register write first */
    *(volatile uint32_t *)(uintptr_t)reg_addr = val;

    if (st->in_hook) {
        return;
    }

    st->in_hook = 1u;

    if (reg_addr == 0x04000540u) {
        bifrost_cap_on_swap_buffers(val);
        st->in_hook = 0u;
        return;
    }

    if (reg_addr == 0x04000400u) {
        cap_gxw_flush(st);
        if (st->gxw.len < st->gxw.cap) {
            st->gx_words[st->gxw.len++] = val;
        } else {
            st->dbg_gx_overflows++;
        }
        if (st->raw_pack_pending > 0u) {
            st->raw_pack_pending--;
        } else {
            uint32_t need = 0u;
            for (int slot = 0; slot < 4; slot++) {
                uint8_t c = (uint8_t)((val >> (slot * 8)) & 0xFFu);
                if (c == GX_CMD_BEGIN_VTXS) {
                    st->has_geometry = 1u;
                }
                need += cap_cmd_param_words(c);
            }
            st->raw_pack_pending = need;
        }
        st->in_hook = 0u;
        return;
    }

    if (reg_addr >= 0x04000440u && reg_addr <= 0x04000580u && (reg_addr & 3u) == 0u) {
        uint8_t cmd = (uint8_t)((reg_addr - 0x04000400u) >> 2u);
        uint32_t need = cap_cmd_param_words(cmd);
        if (need == 0u) {
            st->port_need = 0u;
            st->port_have = 0u;
            cap_gxw_cmd(st, cmd, NULL, 0u);
        } else {
            if (st->port_need == 0u || st->port_cmd != cmd) {
                st->port_cmd  = cmd;
                st->port_need = need;
                st->port_have = 0u;
            }
            if (st->port_have < 32u) {
                st->port_args[st->port_have++] = val;
            }
            if (st->port_have >= st->port_need) {
                cap_gxw_cmd(st, (uint8_t)st->port_cmd, st->port_args, st->port_need);
                st->port_need = 0u;
                st->port_have = 0u;
            }
        }
    }

    st->in_hook = 0u;
}
