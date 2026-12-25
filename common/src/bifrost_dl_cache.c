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

/* In-place pool compaction ordered by slot offset (zero extra arena RAM) */
static void dl_cache_compact(BifrostDlCache *c, uint16_t exclude_id) {
    uint8_t visited[BIFROST_DL_MAX_SLOTS];
    memset(visited, 0, sizeof(visited));

    uint32_t write_off = 0u;
    for (;;) {
        uint32_t best_id = BIFROST_DL_MAX_SLOTS;
        uint32_t best_off = 0xFFFFFFFFu;

        for (uint32_t i = 0u; i < BIFROST_DL_MAX_SLOTS; i++) {
            if (i == exclude_id || visited[i]) continue;
            const BifrostDlSlot *s = &c->slots[i];
            if (s->cap_bytes == 0u || s->total_bytes == 0u) continue;
            if (s->offset < best_off) {
                best_off = s->offset;
                best_id = i;
            }
        }

        if (best_id >= BIFROST_DL_MAX_SLOTS) {
            break;
        }

        visited[best_id] = 1u;
        BifrostDlSlot *s = &c->slots[best_id];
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

static int dl_cache_alloc_slot(BifrostDlCache *c, uint16_t dl_id, uint32_t total_bytes) {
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
        dl_cache_compact(c, dl_id);
        if (c->pool_used + total_bytes > BIFROST_DL_POOL_BYTES) {
            /* Bounded true-LRU eviction (never drops actively CALL_DL'd meshes) */
            uint32_t live_bytes = c->pool_used;
            for (uint32_t step = 0u;
                 step < BIFROST_DL_MAX_SLOTS && (live_bytes + total_bytes > BIFROST_DL_POOL_BYTES);
                 step++) {
                uint32_t victim = BIFROST_DL_MAX_SLOTS;
                uint32_t oldest = 0u;
                for (uint32_t i = 0u; i < BIFROST_DL_MAX_SLOTS; i++) {
                    if (i == dl_id) continue;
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

int bifrost_dl_cache_apply_packet(BifrostDlCache *c, const void *payload, size_t len) {
    if (!c || (len > 0u && !payload)) {
        return -1;
    }

    const uint8_t *bytes = (const uint8_t *)payload;
    size_t off = 0u;
    int applied = 0;

    while (off < len) {
        if (off + sizeof(BifrostDlDefHeader) > len) {
            dl_cache_recompute_active(c);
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
            applied++;
            continue;
        }

        if (hdr.dl_id >= BIFROST_DL_MAX_SLOTS) {
            dl_cache_recompute_active(c);
            return -1;
        }
        if (hdr.total_bytes == 0u || hdr.total_bytes > BIFROST_DL_MAX_BYTES ||
            (hdr.total_bytes & 3u) != 0u) {
            dl_cache_recompute_active(c);
            return -1;
        }
        if (hdr.chunk_bytes == 0u || (hdr.chunk_bytes & 3u) != 0u ||
            (hdr.chunk_offset & 3u) != 0u) {
            dl_cache_recompute_active(c);
            return -1;
        }
        if (hdr.chunk_offset > hdr.total_bytes ||
            (uint32_t)hdr.chunk_bytes > (hdr.total_bytes - hdr.chunk_offset)) {
            dl_cache_recompute_active(c);
            return -1;
        }
        if (off + (size_t)hdr.chunk_bytes > len) {
            dl_cache_recompute_active(c);
            return -1;
        }

        BifrostDlSlot *s = &c->slots[hdr.dl_id];
        if (hdr.chunk_offset == 0u) {
            if (dl_cache_alloc_slot(c, hdr.dl_id, hdr.total_bytes) != 0) {
                off += (size_t)hdr.chunk_bytes;
                continue;
            }
        } else {
            /* Continuation chunk must match an active in-progress definition */
            if (s->cap_bytes < hdr.total_bytes || s->total_bytes != hdr.total_bytes ||
                s->offset + hdr.total_bytes > BIFROST_DL_POOL_BYTES) {
                off += (size_t)hdr.chunk_bytes;
                continue;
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
        applied++;
    }

    dl_cache_recompute_active(c);
    return applied;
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
