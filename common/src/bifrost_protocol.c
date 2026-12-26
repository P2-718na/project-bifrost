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

static const uint16_t s_crc16_ccitt_lut[256] = {
    0x0000u, 0x1021u, 0x2042u, 0x3063u, 0x4084u, 0x50A5u, 0x60C6u, 0x70E7u,
    0x8108u, 0x9129u, 0xA14Au, 0xB16Bu, 0xC18Cu, 0xD1ADu, 0xE1CEu, 0xF1EFu,
    0x1231u, 0x0210u, 0x3273u, 0x2252u, 0x52B5u, 0x4294u, 0x72F7u, 0x62D6u,
    0x9339u, 0x8318u, 0xB37Bu, 0xA35Au, 0xD3BDu, 0xC39Cu, 0xF3FFu, 0xE3DEu,
    0x2462u, 0x3443u, 0x0420u, 0x1401u, 0x64E6u, 0x74C7u, 0x44A4u, 0x5485u,
    0xA56Au, 0xB54Bu, 0x8528u, 0x9509u, 0xE5EEu, 0xF5CFu, 0xC5ACu, 0xD58Du,
    0x3653u, 0x2672u, 0x1611u, 0x0630u, 0x76D7u, 0x66F6u, 0x5695u, 0x46B4u,
    0xB75Bu, 0xA77Au, 0x9719u, 0x8738u, 0xF7DFu, 0xE7FEu, 0xD79Du, 0xC7BCu,
    0x48C4u, 0x58E5u, 0x6886u, 0x78A7u, 0x0840u, 0x1861u, 0x2802u, 0x3823u,
    0xC9CCu, 0xD9EDu, 0xE98Eu, 0xF9AFu, 0x8948u, 0x9969u, 0xA90Au, 0xB92Bu,
    0x5AF5u, 0x4AD4u, 0x7AB7u, 0x6A96u, 0x1A71u, 0x0A50u, 0x3A33u, 0x2A12u,
    0xDBFDu, 0xCBDCu, 0xFBBFu, 0xEB9Eu, 0x9B79u, 0x8B58u, 0xBB3Bu, 0xAB1Au,
    0x6CA6u, 0x7C87u, 0x4CE4u, 0x5CC5u, 0x2C22u, 0x3C03u, 0x0C60u, 0x1C41u,
    0xEDAEu, 0xFD8Fu, 0xCDECu, 0xDDCDu, 0xAD2Au, 0xBD0Bu, 0x8D68u, 0x9D49u,
    0x7E97u, 0x6EB6u, 0x5ED5u, 0x4EF4u, 0x3E13u, 0x2E32u, 0x1E51u, 0x0E70u,
    0xFF9Fu, 0xEFBEu, 0xDFDDu, 0xCFFCu, 0xBF1Bu, 0xAF3Au, 0x9F59u, 0x8F78u,
    0x9188u, 0x81A9u, 0xB1CAu, 0xA1EBu, 0xD10Cu, 0xC12Du, 0xF14Eu, 0xE16Fu,
    0x1080u, 0x00A1u, 0x30C2u, 0x20E3u, 0x5004u, 0x4025u, 0x7046u, 0x6067u,
    0x83B9u, 0x9398u, 0xA3FBu, 0xB3DAu, 0xC33Du, 0xD31Cu, 0xE37Fu, 0xF35Eu,
    0x02B1u, 0x1290u, 0x22F3u, 0x32D2u, 0x4235u, 0x5214u, 0x6277u, 0x7256u,
    0xB5EAu, 0xA5CBu, 0x95A8u, 0x8589u, 0xF56Eu, 0xE54Fu, 0xD52Cu, 0xC50Du,
    0x34E2u, 0x24C3u, 0x14A0u, 0x0481u, 0x7466u, 0x6447u, 0x5424u, 0x4405u,
    0xA7DBu, 0xB7FAu, 0x8799u, 0x97B8u, 0xE75Fu, 0xF77Eu, 0xC71Du, 0xD73Cu,
    0x26D3u, 0x36F2u, 0x0691u, 0x16B0u, 0x6657u, 0x7676u, 0x4615u, 0x5634u,
    0xD94Cu, 0xC96Du, 0xF90Eu, 0xE92Fu, 0x99C8u, 0x89E9u, 0xB98Au, 0xA9ABu,
    0x5844u, 0x4865u, 0x7806u, 0x6827u, 0x18C0u, 0x08E1u, 0x3882u, 0x28A3u,
    0xCB7Du, 0xDB5Cu, 0xEB3Fu, 0xFB1Eu, 0x8BF9u, 0x9BD8u, 0xABBBu, 0xBB9Au,
    0x4A75u, 0x5A54u, 0x6A37u, 0x7A16u, 0x0AF1u, 0x1AD0u, 0x2AB3u, 0x3A92u,
    0xFD2Eu, 0xED0Fu, 0xDD6Cu, 0xCD4Du, 0xBDAAu, 0xAD8Bu, 0x9DE8u, 0x8DC9u,
    0x7C26u, 0x6C07u, 0x5C64u, 0x4C45u, 0x3CA2u, 0x2C83u, 0x1CE0u, 0x0CC1u,
    0xEF1Fu, 0xFF3Eu, 0xCF5Du, 0xDF7Cu, 0xAF9Bu, 0xBFBAu, 0x8FD9u, 0x9FF8u,
    0x6E17u, 0x7E36u, 0x4E55u, 0x5E74u, 0x2E93u, 0x3EB2u, 0x0ED1u, 0x1EF0u
};

uint16_t bifrost_crc16_ccitt(const void *data, size_t len) {
    const uint8_t *bytes = (const uint8_t *)data;
    uint16_t crc = 0xFFFFu;
    size_t i = 0u;
    while (i + 4u <= len) {
        uint8_t idx0 = (uint8_t)(((crc >> 8) ^ bytes[i + 0u]) & 0xFFu);
        crc = (uint16_t)((crc << 8) ^ s_crc16_ccitt_lut[idx0]);
        uint8_t idx1 = (uint8_t)(((crc >> 8) ^ bytes[i + 1u]) & 0xFFu);
        crc = (uint16_t)((crc << 8) ^ s_crc16_ccitt_lut[idx1]);
        uint8_t idx2 = (uint8_t)(((crc >> 8) ^ bytes[i + 2u]) & 0xFFu);
        crc = (uint16_t)((crc << 8) ^ s_crc16_ccitt_lut[idx2]);
        uint8_t idx3 = (uint8_t)(((crc >> 8) ^ bytes[i + 3u]) & 0xFFu);
        crc = (uint16_t)((crc << 8) ^ s_crc16_ccitt_lut[idx3]);
        i += 4u;
    }
    for (; i < len; i++) {
        uint8_t idx = (uint8_t)(((crc >> 8) ^ bytes[i]) & 0xFFu);
        crc = (uint16_t)((crc << 8) ^ s_crc16_ccitt_lut[idx]);
    }
    return crc;
}

static inline void pack_15bytes_to_8px(const uint8_t *s, uint16_t *d) {
    d[0] = (uint16_t)(0x8000u | ((((uint32_t)s[0]        | ((uint32_t)s[1]  << 8)) & 0x7FFFu)));
    d[1] = (uint16_t)(0x8000u | ((((uint32_t)s[1]  >> 7) | ((uint32_t)s[2]  << 1) | ((uint32_t)s[3]  << 9))  & 0x7FFFu));
    d[2] = (uint16_t)(0x8000u | ((((uint32_t)s[3]  >> 6) | ((uint32_t)s[4]  << 2) | ((uint32_t)s[5]  << 10)) & 0x7FFFu));
    d[3] = (uint16_t)(0x8000u | ((((uint32_t)s[5]  >> 5) | ((uint32_t)s[6]  << 3) | ((uint32_t)s[7]  << 11)) & 0x7FFFu));
    d[4] = (uint16_t)(0x8000u | ((((uint32_t)s[7]  >> 4) | ((uint32_t)s[8]  << 4) | ((uint32_t)s[9]  << 12)) & 0x7FFFu));
    d[5] = (uint16_t)(0x8000u | ((((uint32_t)s[9]  >> 3) | ((uint32_t)s[10] << 5) | ((uint32_t)s[11] << 13)) & 0x7FFFu));
    d[6] = (uint16_t)(0x8000u | ((((uint32_t)s[11] >> 2) | ((uint32_t)s[12] << 6) | ((uint32_t)s[13] << 14)) & 0x7FFFu));
    d[7] = (uint16_t)(0x8000u | ((((uint32_t)s[13] >> 1) | ((uint32_t)s[14] << 7)) & 0x7FFFu));
}

size_t bifrost_pack_15bit(const uint8_t *src, size_t src_len, uint16_t *dst_pixels, size_t max_pixels) {
    size_t full_blocks = src_len / 15u;
    size_t rem_bytes = src_len - full_blocks * 15u;
    size_t need_px = full_blocks * 8u + ((rem_bytes * 8u + 14u) / 15u);
    if (need_px > max_pixels) {
        return 0;
    }

    size_t px_out = 0;
    size_t i = 0;
    while (full_blocks-- > 0u) {
        pack_15bytes_to_8px(src + i, dst_pixels + px_out);
        i += 15u;
        px_out += 8u;
    }

    uint32_t bitbuf = 0;
    unsigned int bitcnt = 0;
    for (; i < src_len; i++) {
        bitbuf |= ((uint32_t)src[i]) << bitcnt;
        bitcnt += 8u;
        if (bitcnt >= 15u) {
            dst_pixels[px_out++] = (uint16_t)(0x8000u | (bitbuf & 0x7FFFu));
            bitbuf >>= 15u;
            bitcnt -= 15u;
        }
    }

    if (bitcnt > 0u) {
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

    /* 1. Build 16-byte header first (computes CRC before touching VRAM) */
    BifrostPacketHeader hdr;
    hdr.magic         = BIFROST_PACKET_MAGIC;
    hdr.version       = (uint8_t)BIFROST_PROTOCOL_VERSION;
    hdr.pkt_type      = pkt_type;
    hdr.flags         = flags;
    hdr.frame_id      = frame_id;
    hdr.payload_len   = payload_len;
    hdr.payload_crc16 = (payload_len > 0u) ? bifrost_crc16_ccitt(payload, payload_len) : 0u;

    /* 2. Invalidate sync bar while encoding directly into VRAM_A so VBlank never sees a tear */
    vram_256x192[0] = 0x0000u;

    /* 3. Fast unrolled 15-byte -> 8-pixel packing across header + payload */
    const uint8_t *hdr_bytes = (const uint8_t *)&hdr;
    const uint8_t *pay_bytes = (const uint8_t *)payload;
    size_t px_out = BIFROST_SYNC_PIXELS;

    /* First 15 bytes of header -> 8 pixels */
    pack_15bytes_to_8px(hdr_bytes, vram_256x192 + px_out);
    px_out += 8u;

    uint32_t bitbuf = 0;
    unsigned int bitcnt = 0;
    size_t p_idx = 0;

    if (payload_len >= 14u) {
        /* Bridge hdr[15] + payload[0..13] into one aligned 15-byte block */
        uint8_t bridge[15];
        bridge[0] = hdr_bytes[15];
        memcpy(&bridge[1], pay_bytes, 14u);
        pack_15bytes_to_8px(bridge, vram_256x192 + px_out);
        px_out += 8u;
        p_idx = 14u;

        /* Unrolled bulk loop over remaining aligned 15-byte payload blocks */
        while (p_idx + 15u <= payload_len) {
            pack_15bytes_to_8px(pay_bytes + p_idx, vram_256x192 + px_out);
            p_idx += 15u;
            px_out += 8u;
        }
    } else {
        bitbuf = hdr_bytes[15];
        bitcnt = 8u;
    }

    for (; p_idx < payload_len; p_idx++) {
        bitbuf |= ((uint32_t)pay_bytes[p_idx]) << bitcnt;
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

    /* Clear trailing pixel sentinel */
    if (px_out < BIFROST_VRAM_PIXELS) {
        vram_256x192[px_out] = 0x0000u;
    }

    /* 4. Commit 8-pixel calibration bar LAST so the frame publishes atomically */
    for (size_t i = 0; i < BIFROST_SYNC_PIXELS; i++) {
        vram_256x192[i] = (uint16_t)(0x8000u | s_sync_pattern[i]);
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

static inline uint32_t rgba8_to_rgb555_u32(uint32_t px) {
    return ((px >> 27u) & 0x1Fu) |
           (((px >> 19u) & 0x1Fu) << 5u) |
           (((px >> 11u) & 0x1Fu) << 10u);
}

static inline uint16_t read_morton_rgba8_rgb555(const uint32_t *vram_morton_rgba8, size_t idx) {
    static const uint8_t morton_x[8] = { 0u, 1u, 4u, 5u, 16u, 17u, 20u, 21u };
    const size_t x = idx & 0xFFu;
    const size_t y = idx >> 8u;
    const size_t tile_idx = ((y >> 3u) << 5u) | (x >> 3u);
    const size_t morton = (size_t)morton_x[x & 7u] | ((size_t)morton_x[y & 7u] << 1u);
    return (uint16_t)rgba8_to_rgb555_u32(vram_morton_rgba8[(tile_idx << 6u) | morton]);
}

/* Unpacks 8 tile-aligned horizontal pixels ((px_idx & 7) == 0) in one 8x8 Morton
 * tile row directly into 15 bytes (exact inverse of pack_15bytes_to_8px). */
static inline void unpack_morton_tile_row_8px_to_15bytes(
    const uint32_t *vram_morton_rgba8,
    size_t px_idx,
    uint8_t *d
) {
    static const uint8_t morton_y2[8] = { 0u, 2u, 8u, 10u, 32u, 34u, 40u, 42u };
    const size_t x = px_idx & 0xFFu;
    const size_t y = px_idx >> 8u;
    const size_t tile_idx = ((y >> 3u) << 5u) | (x >> 3u);
    const uint32_t *tp = vram_morton_rgba8 + (tile_idx << 6u) + (size_t)morton_y2[y & 7u];

    const uint32_t p0 = rgba8_to_rgb555_u32(tp[0]);
    const uint32_t p1 = rgba8_to_rgb555_u32(tp[1]);
    const uint32_t p2 = rgba8_to_rgb555_u32(tp[4]);
    const uint32_t p3 = rgba8_to_rgb555_u32(tp[5]);
    const uint32_t p4 = rgba8_to_rgb555_u32(tp[16]);
    const uint32_t p5 = rgba8_to_rgb555_u32(tp[17]);
    const uint32_t p6 = rgba8_to_rgb555_u32(tp[20]);
    const uint32_t p7 = rgba8_to_rgb555_u32(tp[21]);

    d[0]  = (uint8_t)(p0);
    d[1]  = (uint8_t)((p0 >> 8u)  | (p1 << 7u));
    d[2]  = (uint8_t)(p1 >> 1u);
    d[3]  = (uint8_t)((p1 >> 9u)  | (p2 << 6u));
    d[4]  = (uint8_t)(p2 >> 2u);
    d[5]  = (uint8_t)((p2 >> 10u) | (p3 << 5u));
    d[6]  = (uint8_t)(p3 >> 3u);
    d[7]  = (uint8_t)((p3 >> 11u) | (p4 << 4u));
    d[8]  = (uint8_t)(p4 >> 4u);
    d[9]  = (uint8_t)((p4 >> 12u) | (p5 << 3u));
    d[10] = (uint8_t)(p5 >> 5u);
    d[11] = (uint8_t)((p5 >> 13u) | (p6 << 2u));
    d[12] = (uint8_t)(p6 >> 6u);
    d[13] = (uint8_t)((p6 >> 14u) | (p7 << 1u));
    d[14] = (uint8_t)(p7 >> 7u);
}

BifrostStatus bifrost_peek_morton_rgba8_header(
    const uint32_t *vram_morton_rgba8,
    BifrostPacketHeader *out_hdr
) {
    if (vram_morton_rgba8 == NULL || out_hdr == NULL) {
        return BIFROST_ERR_NULL_ARG;
    }

    for (size_t i = 0; i < BIFROST_SYNC_PIXELS; i++) {
        if (read_morton_rgba8_rgb555(vram_morton_rgba8, i) != s_sync_pattern[i]) {
            return BIFROST_ERR_NO_SYNC;
        }
    }

    BifrostPacketHeader hdr;
    uint8_t *hdr_bytes = (uint8_t *)&hdr;
    unpack_morton_tile_row_8px_to_15bytes(vram_morton_rgba8, BIFROST_SYNC_PIXELS, hdr_bytes);
    hdr_bytes[15] = (uint8_t)(read_morton_rgba8_rgb555(vram_morton_rgba8, BIFROST_SYNC_PIXELS + 8u) & 0xFFu);

    if (hdr.magic != BIFROST_PACKET_MAGIC) {
        return BIFROST_ERR_BAD_MAGIC;
    }
    if (hdr.version != BIFROST_PROTOCOL_VERSION) {
        return BIFROST_ERR_BAD_VERSION;
    }
    if ((sizeof(hdr) + (size_t)hdr.payload_len) > BIFROST_MAX_FRAME_BYTES) {
        return BIFROST_ERR_TOO_LARGE;
    }

    *out_hdr = hdr;
    return BIFROST_OK;
}

BifrostStatus bifrost_unpack_morton_rgba8_payload(
    const uint32_t *vram_morton_rgba8,
    const BifrostPacketHeader *hdr,
    void *out_payload,
    size_t max_payload_len
) {
    if (vram_morton_rgba8 == NULL || hdr == NULL) {
        return BIFROST_ERR_NULL_ARG;
    }
    const size_t pay_len = (size_t)hdr->payload_len;
    if (pay_len > max_payload_len ||
        (sizeof(*hdr) + pay_len) > BIFROST_MAX_FRAME_BYTES) {
        return BIFROST_ERR_TOO_LARGE;
    }
    if (pay_len == 0u) {
        return BIFROST_OK;
    }
    if (out_payload == NULL) {
        return BIFROST_ERR_NULL_ARG;
    }

    uint8_t *dst = (uint8_t *)out_payload;
    size_t px_idx = BIFROST_SYNC_PIXELS + 8u; /* px 16: starts at hdr[15] */
    size_t out_idx = 0u;

    if (pay_len >= 14u) {
        uint8_t bridge[15];
        unpack_morton_tile_row_8px_to_15bytes(vram_morton_rgba8, px_idx, bridge);
        memcpy(dst, &bridge[1], 14u);
        px_idx += 8u; /* px 24 (Tile 3, 8-pixel aligned) */
        out_idx = 14u;

        while (out_idx + 15u <= pay_len) {
            unpack_morton_tile_row_8px_to_15bytes(vram_morton_rgba8, px_idx, dst + out_idx);
            px_idx += 8u;
            out_idx += 15u;
        }

        uint32_t bitbuf = 0u;
        unsigned int bitcnt = 0u;
        for (; out_idx < pay_len; out_idx++) {
            while (bitcnt < 8u) {
                bitbuf |= ((uint32_t)read_morton_rgba8_rgb555(vram_morton_rgba8, px_idx++)) << bitcnt;
                bitcnt += 15u;
            }
            dst[out_idx] = (uint8_t)(bitbuf & 0xFFu);
            bitbuf >>= 8u;
            bitcnt -= 8u;
        }
    } else {
        /* Small payload (< 14 B): skip low 8 bits (hdr[15]) of px 16 and unpack remaining bytes */
        uint32_t bitbuf = (uint32_t)read_morton_rgba8_rgb555(vram_morton_rgba8, px_idx++) >> 8u;
        unsigned int bitcnt = 7u;
        for (; out_idx < pay_len; out_idx++) {
            while (bitcnt < 8u) {
                bitbuf |= ((uint32_t)read_morton_rgba8_rgb555(vram_morton_rgba8, px_idx++)) << bitcnt;
                bitcnt += 15u;
            }
            dst[out_idx] = (uint8_t)(bitbuf & 0xFFu);
            bitbuf >>= 8u;
            bitcnt -= 8u;
        }
    }

    return BIFROST_OK;
}

BifrostStatus bifrost_decode_morton_rgba8_frame(
    const uint32_t *vram_morton_rgba8,
    BifrostPacketHeader *out_hdr,
    void *out_payload,
    size_t max_payload_len
) {
    BifrostPacketHeader hdr;
    BifrostStatus st = bifrost_peek_morton_rgba8_header(vram_morton_rgba8, &hdr);
    if (st != BIFROST_OK) {
        return st;
    }
    if ((size_t)hdr.payload_len > max_payload_len) {
        return BIFROST_ERR_TOO_LARGE;
    }

    *out_hdr = hdr;
    if (hdr.payload_len == 0u) {
        return BIFROST_OK;
    }

    st = bifrost_unpack_morton_rgba8_payload(vram_morton_rgba8, &hdr, out_payload, max_payload_len);
    if (st != BIFROST_OK) {
        return st;
    }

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
