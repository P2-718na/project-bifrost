#include "bifrost_protocol.h"
#include <string.h>

static const uint16_t s_sync_pattern[BIFROST_SYNC_PIXELS] = {
    BIFROST_SYNC_P0_WHITE,
    BIFROST_SYNC_P1_RED,
    BIFROST_SYNC_P2_GREEN,
    BIFROST_SYNC_P3_BLUE,
    BIFROST_SYNC_P4_YELLOW,
    BIFROST_SYNC_P5_MAGENTA,
    BIFROST_SYNC_P6_CYAN,
    BIFROST_SYNC_P7_KEY
};

uint16_t bifrost_crc16_ccitt(const void *data, size_t len) {
    const uint8_t *bytes = (const uint8_t *)data;
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)((uint16_t)bytes[i] << 8);
        for (int b = 0; b < 8; b++) {
            if (crc & 0x8000u) {
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

size_t bifrost_pack_15bit(const uint8_t *src, size_t src_len, uint16_t *dst_pixels, size_t max_pixels) {
    uint32_t bitbuf = 0;
    unsigned int bitcnt = 0;
    size_t px_out = 0;

    for (size_t i = 0; i < src_len; i++) {
        bitbuf |= ((uint32_t)src[i]) << bitcnt;
        bitcnt += 8u;
        if (bitcnt >= 15u) {
            if (px_out >= max_pixels) {
                return 0;
            }
            /* Set bit 15 (0x8000) so direct bitmap viewers render opaque pixels */
            dst_pixels[px_out++] = (uint16_t)(0x8000u | (bitbuf & 0x7FFFu));
            bitbuf >>= 15u;
            bitcnt -= 15u;
        }
    }

    if (bitcnt > 0u) {
        if (px_out >= max_pixels) {
            return 0;
        }
        dst_pixels[px_out++] = (uint16_t)(0x8000u | (bitbuf & 0x7FFFu));
    }

    return px_out;
}

void bifrost_unpack_15bit(const uint16_t *src_pixels, uint8_t *dst, size_t dst_len) {
    uint32_t bitbuf = 0;
    unsigned int bitcnt = 0;
    size_t px_idx = 0;

    for (size_t i = 0; i < dst_len; i++) {
        while (bitcnt < 8u) {
            bitbuf |= ((uint32_t)(src_pixels[px_idx++] & 0x7FFFu)) << bitcnt;
            bitcnt += 15u;
        }
        dst[i] = (uint8_t)(bitbuf & 0xFFu);
        bitbuf >>= 8u;
        bitcnt -= 8u;
    }
}

BifrostStatus bifrost_encode_vram_frame(
    uint16_t *vram_256x192,
    uint8_t pkt_type,
    uint16_t flags,
    uint32_t frame_id,
    const void *payload,
    uint16_t payload_len
) {
    if (vram_256x192 == NULL || (payload_len > 0u && payload == NULL)) {
        return BIFROST_ERR_NULL_ARG;
    }

    const size_t total_bytes = sizeof(BifrostPacketHeader) + (size_t)payload_len;
    if (total_bytes > BIFROST_MAX_FRAME_BYTES) {
        return BIFROST_ERR_TOO_LARGE;
    }

    /* 1. Write 8-pixel calibration bar at scanline 0 */
    for (size_t i = 0; i < BIFROST_SYNC_PIXELS; i++) {
        vram_256x192[i] = (uint16_t)(0x8000u | s_sync_pattern[i]);
    }

    /* 2. Build 16-byte header */
    BifrostPacketHeader hdr;
    hdr.magic         = BIFROST_PACKET_MAGIC;
    hdr.version       = (uint8_t)BIFROST_PROTOCOL_VERSION;
    hdr.pkt_type      = pkt_type;
    hdr.flags         = flags;
    hdr.frame_id      = frame_id;
    hdr.payload_len   = payload_len;
    hdr.payload_crc16 = (payload_len > 0u) ? bifrost_crc16_ccitt(payload, payload_len) : 0u;

    /* 3. Stream header + payload seamlessly through one 15-bit accumulator */
    const uint8_t *hdr_bytes = (const uint8_t *)&hdr;
    const uint8_t *pay_bytes = (const uint8_t *)payload;

    uint32_t bitbuf = 0;
    unsigned int bitcnt = 0;
    size_t px_out = BIFROST_SYNC_PIXELS;

    for (size_t i = 0; i < total_bytes; i++) {
        uint8_t b = (i < sizeof(BifrostPacketHeader))
            ? hdr_bytes[i]
            : pay_bytes[i - sizeof(BifrostPacketHeader)];

        bitbuf |= ((uint32_t)b) << bitcnt;
        bitcnt += 8u;
        if (bitcnt >= 15u) {
            vram_256x192[px_out++] = (uint16_t)(0x8000u | (bitbuf & 0x7FFFu));
            bitbuf >>= 15u;
            bitcnt -= 15u;
        }
    }

    if (bitcnt > 0u) {
        vram_256x192[px_out++] = (uint16_t)(0x8000u | (bitbuf & 0x7FFFu));
    }

    /* Clear remaining scanline words on first frame or leave quiet black */
    if (px_out < BIFROST_VRAM_PIXELS) {
        vram_256x192[px_out] = 0x0000u;
    }

    return BIFROST_OK;
}

BifrostStatus bifrost_decode_vram_frame(
    const uint16_t *vram_256x192,
    BifrostPacketHeader *out_hdr,
    void *out_payload,
    size_t max_payload_len
) {
    if (vram_256x192 == NULL || out_hdr == NULL) {
        return BIFROST_ERR_NULL_ARG;
    }

    /* 1. Verify 8-pixel RGB555 sync bar (masking off unused bit 15) */
    for (size_t i = 0; i < BIFROST_SYNC_PIXELS; i++) {
        if ((vram_256x192[i] & 0x7FFFu) != s_sync_pattern[i]) {
            return BIFROST_ERR_NO_SYNC;
        }
    }

    /* 2. Unpack only the 16-byte header first (reads just 9 pixels!) */
    BifrostPacketHeader hdr;
    bifrost_unpack_15bit(&vram_256x192[BIFROST_SYNC_PIXELS], (uint8_t *)&hdr, sizeof(hdr));

    if (hdr.magic != BIFROST_PACKET_MAGIC) {
        return BIFROST_ERR_BAD_MAGIC;
    }
    if (hdr.version != BIFROST_PROTOCOL_VERSION) {
        return BIFROST_ERR_BAD_VERSION;
    }
    if ((size_t)hdr.payload_len > max_payload_len ||
        (sizeof(hdr) + (size_t)hdr.payload_len) > BIFROST_MAX_FRAME_BYTES) {
        return BIFROST_ERR_TOO_LARGE;
    }

    *out_hdr = hdr;

    if (hdr.payload_len == 0u) {
        return BIFROST_OK;
    }
    if (out_payload == NULL) {
        return BIFROST_ERR_NULL_ARG;
    }

    /* 3. Unpack header + payload in one pass (128 bits = 16 bytes header offset) */
    uint32_t bitbuf = 0;
    unsigned int bitcnt = 0;
    size_t px_idx = BIFROST_SYNC_PIXELS;
    uint8_t *dst = (uint8_t *)out_payload;
    const size_t total_bytes = sizeof(hdr) + (size_t)hdr.payload_len;

    for (size_t i = 0; i < total_bytes; i++) {
        while (bitcnt < 8u) {
            bitbuf |= ((uint32_t)(vram_256x192[px_idx++] & 0x7FFFu)) << bitcnt;
            bitcnt += 15u;
        }
        uint8_t b = (uint8_t)(bitbuf & 0xFFu);
        bitbuf >>= 8u;
        bitcnt -= 8u;
        if (i >= sizeof(hdr)) {
            dst[i - sizeof(hdr)] = b;
        }
    }

    /* 4. Verify payload CRC-16 */
    uint16_t actual_crc = bifrost_crc16_ccitt(out_payload, hdr.payload_len);
    if (actual_crc != hdr.payload_crc16) {
        return BIFROST_ERR_CRC_MISMATCH;
    }

    return BIFROST_OK;
}

static inline uint16_t read_morton_rgba8_rgb555(const uint32_t *vram_morton_rgba8, size_t idx) {
    static const uint8_t morton_x[8] = { 0u, 1u, 4u, 5u, 16u, 17u, 20u, 21u };
    const size_t x = idx & 0xFFu;
    const size_t y = idx >> 8u;
    const size_t tile_idx = ((y >> 3u) << 5u) | (x >> 3u);
    const size_t morton = (size_t)morton_x[x & 7u] | ((size_t)morton_x[y & 7u] << 1u);
    const uint32_t px = vram_morton_rgba8[(tile_idx << 6u) | morton];

    const uint16_t r5 = (uint16_t)((px >> 27u) & 0x1Fu);
    const uint16_t g5 = (uint16_t)((px >> 19u) & 0x1Fu);
    const uint16_t b5 = (uint16_t)((px >> 11u) & 0x1Fu);
    return (uint16_t)(r5 | (g5 << 5u) | (b5 << 10u));
}

BifrostStatus bifrost_decode_morton_rgba8_frame(
    const uint32_t *vram_morton_rgba8,
    BifrostPacketHeader *out_hdr,
    void *out_payload,
    size_t max_payload_len
) {
    if (vram_morton_rgba8 == NULL || out_hdr == NULL) {
        return BIFROST_ERR_NULL_ARG;
    }

    /* 1. Fast-path check on pixel 0 first, then full 8-pixel RGB555 sync bar */
    for (size_t i = 0; i < BIFROST_SYNC_PIXELS; i++) {
        if (read_morton_rgba8_rgb555(vram_morton_rgba8, i) != s_sync_pattern[i]) {
            return BIFROST_ERR_NO_SYNC;
        }
    }

    /* 2. Unpack 16-byte header */
    BifrostPacketHeader hdr;
    uint8_t *hdr_bytes = (uint8_t *)&hdr;
    uint32_t bitbuf = 0;
    unsigned int bitcnt = 0;
    size_t px_idx = BIFROST_SYNC_PIXELS;

    for (size_t i = 0; i < sizeof(hdr); i++) {
        while (bitcnt < 8u) {
            bitbuf |= ((uint32_t)read_morton_rgba8_rgb555(vram_morton_rgba8, px_idx++)) << bitcnt;
            bitcnt += 15u;
        }
        hdr_bytes[i] = (uint8_t)(bitbuf & 0xFFu);
        bitbuf >>= 8u;
        bitcnt -= 8u;
    }

    if (hdr.magic != BIFROST_PACKET_MAGIC) {
        return BIFROST_ERR_BAD_MAGIC;
    }
    if (hdr.version != BIFROST_PROTOCOL_VERSION) {
        return BIFROST_ERR_BAD_VERSION;
    }
    if ((size_t)hdr.payload_len > max_payload_len ||
        (sizeof(hdr) + (size_t)hdr.payload_len) > BIFROST_MAX_FRAME_BYTES) {
        return BIFROST_ERR_TOO_LARGE;
    }

    *out_hdr = hdr;

    if (hdr.payload_len == 0u) {
        return BIFROST_OK;
    }
    if (out_payload == NULL) {
        return BIFROST_ERR_NULL_ARG;
    }

    /* 3. Continue unpacking payload seamlessly from remaining bitbuf */
    uint8_t *dst = (uint8_t *)out_payload;
    for (size_t i = 0; i < (size_t)hdr.payload_len; i++) {
        while (bitcnt < 8u) {
            bitbuf |= ((uint32_t)read_morton_rgba8_rgb555(vram_morton_rgba8, px_idx++)) << bitcnt;
            bitcnt += 15u;
        }
        dst[i] = (uint8_t)(bitbuf & 0xFFu);
        bitbuf >>= 8u;
        bitcnt -= 8u;
    }

    /* 4. Verify payload CRC-16 */
    uint16_t actual_crc = bifrost_crc16_ccitt(out_payload, hdr.payload_len);
    if (actual_crc != hdr.payload_crc16) {
        return BIFROST_ERR_CRC_MISMATCH;
    }

    return BIFROST_OK;
}

size_t bifrost_bundle_append(
    uint8_t *buf,
    size_t cap,
    size_t cur_offset,
    uint8_t pkt_type,
    uint8_t flags,
    const void *data,
    uint16_t len
) {
    if (!buf || (len > 0u && !data)) {
        return 0u;
    }
    if ((cur_offset & 3u) != 0u) {
        return 0u;
    }

    const size_t padded_len = ((size_t)len + 3u) & ~3u;
    const size_t need = sizeof(BifrostSubPacketHeader) + padded_len;
    if (cur_offset > cap || need > (cap - cur_offset)) {
        return 0u;
    }

    BifrostSubPacketHeader hdr;
    hdr.pkt_type = pkt_type;
    hdr.flags    = flags;
    hdr.len      = len;

    memcpy(buf + cur_offset, &hdr, sizeof(hdr));
    if (len > 0u) {
        memcpy(buf + cur_offset + sizeof(hdr), data, len);
    }
    if (padded_len > (size_t)len) {
        memset(buf + cur_offset + sizeof(hdr) + (size_t)len, 0, padded_len - (size_t)len);
    }

    return cur_offset + need;
}

bool bifrost_bundle_next(
    const uint8_t *buf,
    size_t total_len,
    size_t *cursor,
    BifrostSubPacketHeader *out_hdr,
    const uint8_t **out_data
) {
    if (!buf || !cursor || !out_hdr || !out_data) {
        return false;
    }
    if (*cursor > total_len || (total_len - *cursor) < sizeof(BifrostSubPacketHeader)) {
        return false;
    }

    BifrostSubPacketHeader hdr;
    memcpy(&hdr, buf + *cursor, sizeof(hdr));

    const size_t padded_len = ((size_t)hdr.len + 3u) & ~3u;
    const size_t step = sizeof(BifrostSubPacketHeader) + padded_len;
    if (step > (total_len - *cursor)) {
        return false;
    }

    *out_hdr = hdr;
    *out_data = buf + *cursor + sizeof(BifrostSubPacketHeader);
    *cursor += step;
    return true;
}
