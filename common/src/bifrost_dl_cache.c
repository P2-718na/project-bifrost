#include "bifrost_dl_cache.h"
#include <string.h>

void bifrost_dl_cache_init(BifrostDlCache *c) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
}

void bifrost_dl_cache_clear(BifrostDlCache *c) {
    if (!c) return;
    memset(c->slots, 0, sizeof(c->slots));
    c->pool_used = 0u;
    c->active_count = 0u;
    c->gen++;
    c->evict_cursor = 0u;
    c->access_tick = 0u;
}

static void dl_cache_recompute_active(BifrostDlCache *c) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < BIFROST_DL_MAX_SLOTS; i++) {
        if (c->slots[i].cap_bytes > 0u && c->slots[i].ready) {
            n++;
        }
    }
    c->active_count = n;
}

/* Single-pass O(N) collect + insertion-sort compaction (zero extra arena RAM).
 * Since allocations append to pool_used, live slots are already nearly sorted
 * by offset, so insertion sort runs in ~O(N) comparisons instead of 256*256. */
static void dl_cache_compact(BifrostDlCache *c, uint16_t exclude_id) {
    uint16_t order[BIFROST_DL_MAX_SLOTS];
    uint32_t count = 0u;

    for (uint32_t i = 0u; i < BIFROST_DL_MAX_SLOTS; i++) {
        if (i == exclude_id) continue;
        const BifrostDlSlot *s = &c->slots[i];
        if (s->cap_bytes == 0u || s->total_bytes == 0u) continue;

        uint32_t off = s->offset;
        uint32_t pos = count++;
        while (pos > 0u && c->slots[order[pos - 1u]].offset > off) {
            order[pos] = order[pos - 1u];
            pos--;
        }
        order[pos] = (uint16_t)i;
    }

    uint32_t write_off = 0u;
    for (uint32_t k = 0u; k < count; k++) {
        BifrostDlSlot *s = &c->slots[order[k]];
        uint32_t live_bytes = (s->total_bytes + 3u) & ~3u;
        if (s->offset != write_off) {
            memmove(c->pool + write_off, c->pool + s->offset, live_bytes);
            s->offset = write_off;
        }
        s->cap_bytes = live_bytes;
        write_off += live_bytes;
    }

    c->pool_used = write_off;
}

static int dl_cache_alloc_slot(
    BifrostDlCache *c,
    uint16_t dl_id,
    uint32_t total_bytes,
    uint16_t pinned_dl_id
) {
    if (total_bytes == 0u || total_bytes > BIFROST_DL_POOL_BYTES) {
        return -1;
    }

    BifrostDlSlot *s = &c->slots[dl_id];

    /* Fast path: reuse existing allocation in place if large enough */
    if (s->cap_bytes >= total_bytes) {
        s->total_bytes = total_bytes;
        s->received_bytes = 0u;
        s->ready = 0u;
        s->last_used = ++c->access_tick;
        return 0;
    }

    /* Detach old allocation before searching/compacting */
    s->cap_bytes = 0u;
    s->total_bytes = 0u;
    s->received_bytes = 0u;
    s->last_used = 0u;
    s->ready = 0u;

    if (c->pool_used + total_bytes > BIFROST_DL_POOL_BYTES) {
        /* Compute exact live bytes first so we NEVER run compaction twice */
        uint32_t live_bytes = 0u;
        for (uint32_t i = 0u; i < BIFROST_DL_MAX_SLOTS; i++) {
            const BifrostDlSlot *vs = &c->slots[i];
            if (vs->cap_bytes > 0u && vs->total_bytes > 0u) {
                live_bytes += (vs->total_bytes + 3u) & ~3u;
            }
        }

        /* Bounded true-LRU eviction (never drops actively CALL_DL'd or pinned meshes) */
        for (uint32_t step = 0u;
             step < BIFROST_DL_MAX_SLOTS && (live_bytes + total_bytes > BIFROST_DL_POOL_BYTES);
             step++) {
            uint32_t victim = BIFROST_DL_MAX_SLOTS;
            uint32_t oldest = 0u;
            for (uint32_t i = 0u; i < BIFROST_DL_MAX_SLOTS; i++) {
                if (i == dl_id || i == pinned_dl_id) continue;
                const BifrostDlSlot *vs = &c->slots[i];
                if (vs->cap_bytes == 0u) continue;
                if (victim == BIFROST_DL_MAX_SLOTS || vs->last_used < oldest) {
                    victim = i;
                    oldest = vs->last_used;
                }
            }
            if (victim >= BIFROST_DL_MAX_SLOTS) {
                break;
            }
            BifrostDlSlot *vs = &c->slots[victim];
            uint32_t freed = (vs->total_bytes + 3u) & ~3u;
            if (freed <= live_bytes) {
                live_bytes -= freed;
            } else {
                live_bytes = 0u;
            }
            vs->offset = 0u;
            vs->total_bytes = 0u;
            vs->received_bytes = 0u;
            vs->cap_bytes = 0u;
            vs->last_used = 0u;
            vs->ready = 0u;
        }

        dl_cache_compact(c, dl_id);
        if (c->pool_used + total_bytes > BIFROST_DL_POOL_BYTES) {
            return -1;
        }
    }

    s->offset = c->pool_used;
    s->cap_bytes = total_bytes;
    s->total_bytes = total_bytes;
    s->received_bytes = 0u;
    s->last_used = ++c->access_tick;
    s->ready = 0u;
    c->pool_used += total_bytes;
    return 0;
}

static int dl_cache_apply_one_record(
    BifrostDlCache *c,
    const uint8_t *bytes,
    size_t len,
    size_t *off_io,
    uint16_t pinned_dl_id,
    int *out_applied
) {
    size_t off = *off_io;
    *out_applied = 0;

    if (off + sizeof(BifrostDlDefHeader) > len) {
        return -1;
    }

    BifrostDlDefHeader hdr;
    memcpy(&hdr, bytes + off, sizeof(hdr));
    off += sizeof(hdr);

    if ((hdr.flags & BIFROST_DL_DEF_FLAG_CLEAR_ALL) != 0u) {
        bifrost_dl_cache_clear(c);
    }

    if (hdr.chunk_bytes == 0u && hdr.total_bytes == 0u &&
        (hdr.flags & BIFROST_DL_DEF_FLAG_CLEAR_ALL) != 0u) {
        *off_io = off;
        *out_applied = 1;
        return 1;
    }

    if (hdr.dl_id >= BIFROST_DL_MAX_SLOTS) {
        return -1;
    }
    if (hdr.total_bytes == 0u || hdr.total_bytes > BIFROST_DL_MAX_BYTES ||
        (hdr.total_bytes & 3u) != 0u) {
        return -1;
    }
    if (hdr.chunk_bytes == 0u || (hdr.chunk_bytes & 3u) != 0u ||
        (hdr.chunk_offset & 3u) != 0u) {
        return -1;
    }
    if (hdr.chunk_offset > hdr.total_bytes ||
        (uint32_t)hdr.chunk_bytes > (hdr.total_bytes - hdr.chunk_offset)) {
        return -1;
    }
    if (off + (size_t)hdr.chunk_bytes > len) {
        return -1;
    }

    /* Do not overwrite an actively pinned mid-slice CALL_DL slot */
    if (hdr.dl_id == pinned_dl_id) {
        *off_io = off + (size_t)hdr.chunk_bytes;
        return 1;
    }

    BifrostDlSlot *s = &c->slots[hdr.dl_id];
    if (hdr.chunk_offset == 0u) {
        if (dl_cache_alloc_slot(c, hdr.dl_id, hdr.total_bytes, pinned_dl_id) != 0) {
            *off_io = off + (size_t)hdr.chunk_bytes;
            return 1;
        }
    } else {
        /* Continuation chunk must match an active in-progress definition */
        if (s->cap_bytes < hdr.total_bytes || s->total_bytes != hdr.total_bytes ||
            s->offset + hdr.total_bytes > BIFROST_DL_POOL_BYTES) {
            *off_io = off + (size_t)hdr.chunk_bytes;
            return 1;
        }
    }

    memcpy(c->pool + s->offset + hdr.chunk_offset, bytes + off, hdr.chunk_bytes);
    s->last_used = ++c->access_tick;
    off += (size_t)hdr.chunk_bytes;

    /* Advance contiguous watermark (idempotent for exact re-sends at offset 0) */
    if (hdr.chunk_offset == 0u && hdr.chunk_bytes == hdr.total_bytes) {
        s->received_bytes = hdr.total_bytes;
        s->ready = 1u;
    } else if (hdr.chunk_offset <= s->received_bytes) {
        uint32_t end_off = hdr.chunk_offset + (uint32_t)hdr.chunk_bytes;
        if (end_off > s->received_bytes) {
            s->received_bytes = end_off;
        }
        if (s->received_bytes >= s->total_bytes) {
            s->ready = 1u;
        }
    }

    c->gen++;
    *off_io = off;
    *out_applied = 1;
    return 1;
}

int bifrost_dl_cache_apply_step(
    BifrostDlCache *c,
    const void *payload,
    size_t len,
    size_t *cursor,
    uint16_t pinned_dl_id
) {
    if (!c || !cursor || (len > 0u && !payload)) {
        return -1;
    }
    if (*cursor >= len) {
        dl_cache_recompute_active(c);
        return 0;
    }

    int applied = 0;
    int rc = dl_cache_apply_one_record(c, (const uint8_t *)payload, len, cursor, pinned_dl_id, &applied);
    if (rc < 0 || *cursor >= len) {
        dl_cache_recompute_active(c);
    }
    return rc;
}

int bifrost_dl_cache_apply_packet(BifrostDlCache *c, const void *payload, size_t len) {
    if (!c || (len > 0u && !payload)) {
        return -1;
    }

    const uint8_t *bytes = (const uint8_t *)payload;
    size_t off = 0u;
    int total_applied = 0;

    while (off < len) {
        int applied = 0;
        if (dl_cache_apply_one_record(c, bytes, len, &off, BIFROST_DL_MAX_SLOTS, &applied) < 0) {
            dl_cache_recompute_active(c);
            return -1;
        }
        total_applied += applied;
    }

    dl_cache_recompute_active(c);
    return total_applied;
}

const uint32_t *bifrost_dl_cache_lookup(
    const BifrostDlCache *c,
    uint16_t dl_id,
    size_t *out_word_count
) {
    if (out_word_count) {
        *out_word_count = 0u;
    }
    if (!c || dl_id >= BIFROST_DL_MAX_SLOTS) {
        return NULL;
    }
    const BifrostDlSlot *s = &c->slots[dl_id];
    if (!s->ready || s->total_bytes < 4u ||
        s->offset + s->total_bytes > BIFROST_DL_POOL_BYTES) {
        return NULL;
    }
    if (out_word_count) {
        *out_word_count = (size_t)(s->total_bytes >> 2u);
    }
    return (const uint32_t *)(c->pool + s->offset);
}
