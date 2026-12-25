CROSS   ?= arm-none-eabi-
CC      := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
OBJDUMP := $(CROSS)objdump
NM      := $(CROSS)nm
PICASSO := /opt/devkitpro/tools/bin/picasso

BUILD_DIR := build
TARGET    := $(BUILD_DIR)/arm11_renderer.bin
ELF       := $(BUILD_DIR)/arm11_renderer.elf
VSH_SRC   := ../ctr_harness/source/vshader.v.pica
VSH_BIN   := $(BUILD_DIR)/vshader.shbin
VSH_HDR   := $(BUILD_DIR)/vshader_pica.h
OBJS      := $(BUILD_DIR)/stage4_renderer.o $(BUILD_DIR)/bifrost_protocol.o $(BUILD_DIR)/bifrost_gxfifo.o $(BUILD_DIR)/bifrost_texture.o $(BUILD_DIR)/bifrost_dl_cache.o
MAX_BYTES := 32768

CFLAGS_THUMB_OS := -mcpu=mpcore -mthumb -mthumb-interwork -mfpu=vfp -mfloat-abi=softfp -Os -ffreestanding -nostdlib -fno-builtin \
                   -ffunction-sections -fdata-sections -Wall -Wextra -Werror \
                   -DBIFROST_DL_POOL_BYTES=196608u \
                   -I../common/include
CFLAGS_THUMB_O2 := -mcpu=mpcore -mthumb -mthumb-interwork -mfpu=vfp -mfloat-abi=softfp -O2 -ffreestanding -nostdlib -fno-builtin \
                   -ffunction-sections -fdata-sections -Wall -Wextra -Werror \
                   -DBIFROST_DL_POOL_BYTES=196608u \
                   -I../common/include -I$(BUILD_DIR)
CFLAGS_ARM_VFP  := -mcpu=mpcore -marm -mthumb-interwork -mfpu=vfp -mfloat-abi=softfp -O2 -ffreestanding -nostdlib -fno-builtin \
                   -ffunction-sections -fdata-sections -Wall -Wextra -Werror \
                   -DBIFROST_DL_POOL_BYTES=196608u \
                   -I../common/include

.PHONY: all clean disasm

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(VSH_BIN): $(VSH_SRC) | $(BUILD_DIR)
	$(PICASSO) -o $@ $<

$(VSH_HDR): $(VSH_BIN) tools/gen_vshader_h.py
	python3 tools/gen_vshader_h.py $(VSH_BIN) $@

$(BUILD_DIR)/stage4_renderer.o: src/stage4_renderer.c $(VSH_HDR) ../common/include/bifrost_protocol.h ../common/include/bifrost_gxfifo.h ../common/include/bifrost_texture.h ../common/include/bifrost_dl_cache.h | $(BUILD_DIR)
	$(CC) $(CFLAGS_THUMB_O2) -c -o $@ $<

$(BUILD_DIR)/bifrost_protocol.o: ../common/src/bifrost_protocol.c ../common/include/bifrost_protocol.h | $(BUILD_DIR)
	$(CC) $(CFLAGS_ARM_VFP) -c -o $@ $<

$(BUILD_DIR)/bifrost_gxfifo.o: ../common/src/bifrost_gxfifo.c ../common/include/bifrost_gxfifo.h ../common/include/bifrost_dl_cache.h | $(BUILD_DIR)
	$(CC) $(CFLAGS_ARM_VFP) -c -o $@ $<

$(BUILD_DIR)/bifrost_texture.o: ../common/src/bifrost_texture.c ../common/include/bifrost_texture.h | $(BUILD_DIR)
	$(CC) $(CFLAGS_ARM_VFP) -c -o $@ $<

$(BUILD_DIR)/bifrost_dl_cache.o: ../common/src/bifrost_dl_cache.c ../common/include/bifrost_dl_cache.h | $(BUILD_DIR)
	$(CC) $(CFLAGS_THUMB_OS) -c -o $@ $<

$(ELF): $(OBJS) linker.ld
	$(CC) -mcpu=mpcore -mthumb-interwork -mfpu=vfp -mfloat-abi=softfp -nostdlib -Wl,-T,linker.ld -Wl,--gc-sections -o $@ $(OBJS) -lgcc

$(TARGET): $(ELF)
	$(OBJCOPY) -O binary $< $@
	@python3 -c 'import pathlib; p=pathlib.Path("$@"); d=p.read_bytes(); assert len(d) > 0, "Empty renderer binary"; pad=(4-(len(d)%4))%4; d=d+(b"\x00"*pad); p.write_bytes(d) if pad else None; assert len(d) <= $(MAX_BYTES), f"Renderer size {len(d)} exceeds {$(MAX_BYTES)} B"; print(f"[+] Built $@: {len(d)} / $(MAX_BYTES) bytes ({$(MAX_BYTES)-len(d)} bytes spare in 0x0012F000)")'
	@if $(NM) -u $(ELF) | grep -q .; then \
		echo "[FAIL] Undefined symbols in $(ELF):"; $(NM) -u $(ELF); exit 1; \
	fi
	@if $(OBJDUMP) -h $(ELF) | grep -E ' \.data| \.bss'; then \
		echo "[FAIL] Writable .data/.bss section found in $(ELF)!"; exit 1; \
	fi

disasm: $(ELF)
	$(OBJDUMP) -d $(ELF)

clean:
	rm -rf $(BUILD_DIR)
