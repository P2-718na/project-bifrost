#ifndef BIFROST_MELONDS_BRIDGE_H
#define BIFROST_MELONDS_BRIDGE_H

#include <stdint.h>
#include <stdbool.h>

/*
 * Project Bifrost — melonDS VRAM_A (MODE_FB0) -> TCP Bridge
 *
 * Called once per frame from GPU::FinishFrame() right after ARM9's VBlank DMA
 * completes. When Engine A is in MODE_FB0 (bits [17:16] == 2, VRAM block A)
 * and the first 8 RGB555 pixels match the BFR1 calibration sync bar, sends the
 * raw 98,304-byte VRAM_A framebuffer over TCP to pc_previewer:
 *
 *   [uint32_t LE byte_len (98304)][98,304 bytes of raw VRAM_A RGB555]
 *
 * Environment variables (read once at startup):
 *   BIFROST_TCP_HOST  Target host (default: 127.0.0.1)
 *   BIFROST_TCP_PORT  Target port (default: 19400; 0 disables bridge)
 *   BIFROST_EXT_RAM   Set to "1" to enable 16 MB Main RAM + 134 MHz ARM9 in DS mode
 */
void bifrost_bridge_on_frame(uint32_t dispcnt_a, const uint8_t *vram_a);
bool bifrost_bridge_ext_ram_enabled(void);

#endif /* BIFROST_MELONDS_BRIDGE_H */
