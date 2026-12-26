#ifndef BIFROST_DL_CACHE_H
#define BIFROST_DL_CACHE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Phase 4b: Static NSBMD Display-List Cache (Freestanding, Zero malloc)
 * =========================================================================
 * Caches immutable/rarely-changing NNS_G3dGeSendDL display lists across the
 * VRAM_A tunnel so steady-state race frames emit compact 8-byte
 * GX_CMD_BIFROST_CALL_DL (0xFE) references instead of re-sending ~120 KB
 * of raw GXFIFO words every frame.
 */

#define BIFROST_DL_MAX_SLOTS         256u
#define BIFROST_DL_MAX_BYTES         32768u /* Max single cached DL (4 B aligned) */
#ifndef BIFROST_DL_POOL_BYTES
#define BIFROST_DL_POOL_BYTES        (384u * 1024u) /* 384 KB flat arena (fits VRAM Bank B) */
#endif
#define BIFROST_DL_DEF_FLAG_CLEAR_ALL (1u << 0u)

/* 16-byte wire header preceding each DL chunk inside BIFROST_PKT_DL_DEF (0x06) */
typedef struct {
    uint16_t dl_id;
    uint16_t flags;
    uint32_t total_bytes;
    uint32_t chunk_offset;
    uint16_t chunk_bytes;
    uint16_t reserved;
} BifrostDlDefHeader;

typedef struct {
    uint32_t offset;
    uint32_t total_bytes;
    uint32_t received_bytes;
    uint32_t cap_bytes;
    uint32_t last_used;
    uint8_t  ready;
    uint8_t  pad[3];
} BifrostDlSlot;

typedef struct {
    uint8_t       pool[BIFROST_DL_POOL_BYTES];
    BifrostDlSlot slots[BIFROST_DL_MAX_SLOTS];
    uint32_t      pool_used;
    uint32_t      active_count;
    uint32_t      gen;
    uint32_t      evict_cursor;
    uint32_t      access_tick;
} BifrostDlCache;

void bifrost_dl_cache_init(BifrostDlCache *c);
void bifrost_dl_cache_clear(BifrostDlCache *c);

/*
 * Applies one or more back-to-back 4-byte-aligned (BifrostDlDefHeader + chunk)
 * records from a BIFROST_PKT_DL_DEF (0x06) payload.
 * Returns number of chunks applied (>= 0), or -1 on malformed input.
 */
int bifrost_dl_cache_apply_packet(BifrostDlCache *c, const void *payload, size_t len);

/*
 * Cooperative single-record step of bifrost_dl_cache_apply_packet().
 * Processes at most one (BifrostDlDefHeader + chunk) record at *cursor, never
 * evicting `pinned_dl_id` (pass BIFROST_DL_MAX_SLOTS if none is pinned).
 * Returns 1 when a record was processed (*cursor advanced), 0 when *cursor >= len,
 * or -1 on malformed input.
 */
int bifrost_dl_cache_apply_step(
    BifrostDlCache *c,
    const void *payload,
    size_t len,
    size_t *cursor,
    uint16_t pinned_dl_id
);

/*
 * Looks up a completed display list by slot ID.
 * Returns aligned pointer to 32-bit GXFIFO words (and writes word count) if
 * ready, or NULL otherwise.
 */
const uint32_t *bifrost_dl_cache_lookup(
    const BifrostDlCache *c,
    uint16_t dl_id,
    size_t *out_word_count
);

#ifdef __cplusplus
}
#endif

#endif /* BIFROST_DL_CACHE_H */
