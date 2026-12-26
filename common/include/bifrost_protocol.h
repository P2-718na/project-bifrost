#ifndef BIFROST_PROTOCOL_H
#define BIFROST_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * 1. LGYFB1 (VRAM_A 256x192x15-bit) High-Bandwidth Data Tunnel
 * =========================================================================
 * In DS MODE_FB0, Engine A scans out VRAM_A (256x192 uint16_t pixels) directly
 * to the Top Screen PPU -> 3DS LGYFB1 capture DMA -> 3DS VRAM.
 * Bits [14:0] (BGR555) are preserved losslessly (15 bits per pixel).
 *
 * Pixels [0..7] carry an 8-color RGB555 calibration sentinel so ARM11 can
 * auto-detect LGYFB1's buffer base, Morton 8x8 tiling, and 90-deg rotation.
 * Pixels [8..49151] (49,144 pixels) carry up to 92,145 lossless bytes/frame.
 */

#define BIFROST_VRAM_WIDTH             256u
#define BIFROST_VRAM_HEIGHT            192u
#define BIFROST_VRAM_PIXELS            (BIFROST_VRAM_WIDTH * BIFROST_VRAM_HEIGHT)
#define BIFROST_SYNC_PIXELS            8u
#define BIFROST_DATA_PIXELS            (BIFROST_VRAM_PIXELS - BIFROST_SYNC_PIXELS)
#define BIFROST_MAX_FRAME_BYTES        ((BIFROST_DATA_PIXELS * 15u) / 8u) /* 92,145 bytes */

#define BIFROST_PACKET_MAGIC           0x31524642u /* ASCII 'BFR1' (little-endian) */
#define BIFROST_PROTOCOL_VERSION       1u

/* 8-pixel RGB555 calibration bar at scanline 0, x = 0..7 */
#define BIFROST_SYNC_P0_WHITE          0x7FFFu
#define BIFROST_SYNC_P1_RED            0x001Fu
#define BIFROST_SYNC_P2_GREEN          0x03E0u
#define BIFROST_SYNC_P3_BLUE           0x7C00u
#define BIFROST_SYNC_P4_YELLOW         0x03FFu
#define BIFROST_SYNC_P5_MAGENTA        0x7C1Fu
#define BIFROST_SYNC_P6_CYAN           0x7FE0u
#define BIFROST_SYNC_P7_KEY            0x5294u

typedef enum {
    BIFROST_PKT_NOP        = 0x00,
    BIFROST_PKT_GXFIFO     = 0x01, /* Phase 1: Packed DS GXFIFO 3D command stream  */
    BIFROST_PKT_TEX_DELTA  = 0x02, /* Phase 2 (Reserved): Dirty Texture/Pltt block */
    BIFROST_PKT_OAM_HUD    = 0x03, /* Phase 2 (Reserved): Top-Screen 2D OAM/BG HUD */
    BIFROST_PKT_DISPCAP    = 0x04, /* Phase 2 (Reserved): DISPCAPCNT render-to-tex */
    BIFROST_PKT_BUNDLE     = 0x05, /* Phase 3a: Framed container of sub-packets    */
    BIFROST_PKT_DL_DEF     = 0x06, /* Phase 4b: Define/upload cached display list  */
    BIFROST_PKT_DIAG_PING  = 0x7F  /* LGYFB1 link self-test payload                */
} BifrostPacketType;

/* 4-byte-aligned sub-packet header used inside BIFROST_PKT_BUNDLE (0x05) */
typedef struct {
    uint8_t  pkt_type;      /* BifrostPacketType (e.g. TEX_DELTA, GXFIFO)       */
    uint8_t  flags;         /* Sub-packet flags (reserved, 0)                   */
    uint16_t len;           /* Exact byte length of payload (padded to 4 B)     */
} BifrostSubPacketHeader;   /* 4 bytes exact                                    */

typedef enum {
    BIFROST_FLAG_FRAME_END       = (1u << 0), /* Triggers buffer swap on consumer */
    BIFROST_FLAG_WIDESCREEN_15_9 = (1u << 1), /* True 400x240 (0.8x proj[0][0])   */
    BIFROST_FLAG_PILLARBOX_4_3   = (1u << 2), /* Exact 320x240 4:3 centered       */
    BIFROST_FLAG_DIAG_GATE_EN    = (1u << 7), /* Enables stage gate & LED overlay */
    BIFROST_FLAG_DIAG_GATE_SHIFT = 8u,        /* Bits [9:8] = gate G0(0)..G3(3)   */
    BIFROST_FLAG_DIAG_GATE_MASK  = (3u << 8),
    BIFROST_FLAG_STRESS_SHIFT    = 10u,       /* Bits [11:10] = decoupled probe 0..3 */
    BIFROST_FLAG_STRESS_MASK     = (3u << 10)
} BifrostPacketFlags;

typedef struct {
    uint32_t magic;         /* Must equal BIFROST_PACKET_MAGIC ('BFR1')         */
    uint8_t  version;       /* BIFROST_PROTOCOL_VERSION (1)                     */
    uint8_t  pkt_type;      /* BifrostPacketType                                */
    uint16_t flags;         /* BifrostPacketFlags                               */
    uint32_t frame_id;      /* Monotonically increasing frame counter           */
    uint16_t payload_len;   /* Byte length of payload immediately after header  */
    uint16_t payload_crc16; /* CRC-16/CCITT-FALSE over payload[0..payload_len)  */
} BifrostPacketHeader;      /* 16 bytes exact                                   */

typedef enum {
    BIFROST_OK = 0,
    BIFROST_ERR_NULL_ARG = -1,
    BIFROST_ERR_TOO_LARGE = -2,
    BIFROST_ERR_NO_SYNC = -3,
    BIFROST_ERR_BAD_MAGIC = -4,
    BIFROST_ERR_BAD_VERSION = -5,
    BIFROST_ERR_CRC_MISMATCH = -6
} BifrostStatus;

/* =========================================================================
 * 2. RTCom (LGY_RTC 0x1EC47100 <-> NDS ARM7 REG_RTC) Control & RPC Channel
 * =========================================================================
 * Matches Bifrost-embedded TWPatch RTCom handler (VAddr 0x0031F328 O3DS / 0x0031F580 N3DS):
 *   - Plugin is embedded at build time inside TwlBg.cxi .text (DsFatalError
 *     vtable cave, kernel-mapped R-X at boot — zero runtime upload or svc 0x7A):
 *       * N3DS TwlBg_n3ds.cxi: 0x00302728 .. 0x003029AC (644 bytes, Thumb-1 | 1)
 *       * O3DS TwlBg.cxi     : 0x003026BC .. 0x00302940 (644 bytes, Thumb-1 | 1)
 *   - 0x44: Execute Thumb-1 function uint8_t fn(uint8_t param, uint32_t step_idx)
 *           and return 8-bit status via RTC_REG_CLKADJ (+0x12). Multi-step calls
 *           continue with CONT_NEXT (0x81).
 *   - 0x83: Keepalive (replies 0x82 and stays in RTCom loop)
 *   - 0xFE: End transaction (clears LGY_RTC +0x13 to 0x00 and exits RTCom)
 */

#define BIFROST_RTCOM_CMD_UPLOAD       0x41u
#define BIFROST_RTCOM_CMD_FLUSH_ICACHE 0x42u
#define BIFROST_RTCOM_CMD_EXEC         0x44u

#define BIFROST_RTCOM_STAT_READY       0x80u
#define BIFROST_RTCOM_CONT_NEXT        0x81u
#define BIFROST_RTCOM_STAT_DONE        0x82u
#define BIFROST_RTCOM_CMD_KEEPALIVE    0x83u
#define BIFROST_RTCOM_CMD_END          0xFEu
#define BIFROST_RTCOM_CONT_END         BIFROST_RTCOM_CMD_END

#define BIFROST_ARM11_CAVE_MAX_SIZE    644u        /* 0x284 bytes in .text cave   */
#define BIFROST_ARM11_DATA_BASE        0x00202000u /* Dedicated RW data page      */
#define BIFROST_ARM11_VRAM_HIT_ADDR    0x0020200Cu /* g_vram_hit_addr in RW page  */

/* Sub-commands passed in `param` (step 0) of BIFROST_RTCOM_CMD_EXEC (0x44) */
#define BIFROST_RPC_PING               0x10u /* Returns BIFROST_RPC_ACK_MAGIC     */
#define BIFROST_RPC_GET_CALL_COUNT     0x11u /* Returns low 8 bits of call count  */
#define BIFROST_RPC_PROBE_LGYFB1       0x20u /* Scans 3DS VRAM for LGYFB1 packet  */
#define BIFROST_RPC_GET_LAST_FRAME_LO  0x21u /* Low byte of last decoded frame_id */
#define BIFROST_RPC_ENABLE_DMPGL_HOOK  0x30u /* Read-only callsite sig verify (0x3A=N3DS, 0x3B=O3DS, 0xFE=mismatch) */
#define BIFROST_RPC_DISABLE_DMPGL_HOOK 0x31u /* Clear signature status (returns 0x31) */
#define BIFROST_RPC_PEEK32             0x40u /* Multi-step 32-bit ARM11 memory read (steps 1..4=addr LE, 5..8=val LE) */

#define BIFROST_RPC_ACK_MAGIC          0xB1u /* 'B1' = Bifrost v1 online          */

/* Bitmask returned by BIFROST_RPC_PROBE_LGYFB1 */
#define BIFROST_PROBE_FOUND_SYNC       (1u << 0)
#define BIFROST_PROBE_MORTON_TILED     (1u << 1)
#define BIFROST_PROBE_FOUND_MAGIC      (1u << 2)
#define BIFROST_PROBE_CRC_VALID        (1u << 3)
#define BIFROST_PROBE_HOOK_ACTIVE      (1u << 4)

/* =========================================================================
 * Protocol API
 * ========================================================================= */

uint16_t bifrost_crc16_ccitt(const void *data, size_t len);

/* Raw 15-bit bitstream <-> RGB555 pixel packing helpers */
size_t bifrost_pack_15bit(const uint8_t *src, size_t src_len, uint16_t *dst_pixels, size_t max_pixels);
void   bifrost_unpack_15bit(const uint16_t *src_pixels, uint8_t *dst, size_t dst_len);

/* Full VRAM_A (256x192) frame encoder & decoder */
BifrostStatus bifrost_encode_vram_frame(
    uint16_t *vram_256x192,
    uint8_t pkt_type,
    uint16_t flags,
    uint32_t frame_id,
    const void *payload,
    uint16_t payload_len
);

BifrostStatus bifrost_decode_vram_frame(
    const uint16_t *vram_256x192,
    BifrostPacketHeader *out_hdr,
    void *out_payload,
    size_t max_payload_len
);

/* Validates sync bar + 16-byte header only (reads first 17 pixels inside band 0) */
BifrostStatus bifrost_peek_morton_rgba8_header(
    const uint32_t *vram_morton_rgba8,
    BifrostPacketHeader *out_hdr
);

/* Fast unrolled payload-only unpack from 8x8 Morton RGBA8 capture buffer after
 * bifrost_peek_morton_rgba8_header() succeeds (defers CRC-16 out of VBlank). */
BifrostStatus bifrost_unpack_morton_rgba8_payload(
    const uint32_t *vram_morton_rgba8,
    const BifrostPacketHeader *hdr,
    void *out_payload,
    size_t max_payload_len
);

/* Decodes a 256x192 8x8 Morton Z-order RGBA8 capture buffer (3DS LGYFB1 @ 0x1F3A8180) */
BifrostStatus bifrost_decode_morton_rgba8_frame(
    const uint32_t *vram_morton_rgba8,
    BifrostPacketHeader *out_hdr,
    void *out_payload,
    size_t max_payload_len
);

/*
 * BIFROST_PKT_BUNDLE (0x05) helpers.
 * Each sub-packet is padded to a 4-byte boundary so nested GXFIFO streams
 * remain naturally 4-byte aligned.
 *   append: returns new byte offset on success, or 0 on overflow/invalid arg.
 *   next  : advances *cursor and returns true while sub-packets remain.
 */
size_t bifrost_bundle_append(
    uint8_t *buf,
    size_t cap,
    size_t cur_offset,
    uint8_t pkt_type,
    uint8_t flags,
    const void *data,
    uint16_t len
);

bool bifrost_bundle_next(
    const uint8_t *buf,
    size_t total_len,
    size_t *cursor,
    BifrostSubPacketHeader *out_hdr,
    const uint8_t **out_data
);

#ifdef __cplusplus
}
#endif

#endif /* BIFROST_PROTOCOL_H */
