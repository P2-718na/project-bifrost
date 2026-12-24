CROSS   ?= arm-none-eabi-
CC      := $(CROSS)gcc
AS      := $(CROSS)as
OBJCOPY := $(CROSS)objcopy
OBJDUMP := $(CROSS)objdump
NM      := $(CROSS)nm

BUILD_DIR := build
TARGET    := $(BUILD_DIR)/bifrost_capture.bin
ELF       := $(BUILD_DIR)/bifrost_capture.elf
OBJS      := $(BUILD_DIR)/entry.o $(BUILD_DIR)/capture.o $(BUILD_DIR)/bifrost_protocol.o $(BUILD_DIR)/bifrost_texture.o
MAX_BYTES := 16384

CFLAGS := -mcpu=arm946e-s -marm -O2 -ffreestanding -nostdlib -fno-builtin \
          -ffunction-sections -fdata-sections -Wall -Wextra -Werror \
          -Iinclude -I../common/include
CFLAGS_SIZE := -mcpu=arm946e-s -marm -Os -ffreestanding -nostdlib -fno-builtin \
               -ffunction-sections -fdata-sections -Wall -Wextra -Werror \
               -Iinclude -I../common/include

.PHONY: all clean disasm

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/entry.o: src/entry.S | $(BUILD_DIR)
	$(CC) -mcpu=arm946e-s -marm -c -o $@ $<

$(BUILD_DIR)/capture.o: src/capture.c include/bifrost_capture.h ../common/include/bifrost_protocol.h ../common/include/bifrost_texture.h ../common/include/bifrost_dl_cache.h ../common/include/bifrost_gxfifo.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD_DIR)/bifrost_protocol.o: ../common/src/bifrost_protocol.c ../common/include/bifrost_protocol.h | $(BUILD_DIR)
	$(CC) $(CFLAGS_SIZE) -c -o $@ $<

$(BUILD_DIR)/bifrost_texture.o: ../common/src/bifrost_texture.c ../common/include/bifrost_texture.h | $(BUILD_DIR)
	$(CC) $(CFLAGS_SIZE) -c -o $@ $<

$(ELF): $(OBJS) linker.ld
	$(CC) -mcpu=arm946e-s -marm -nostdlib -Wl,-T,linker.ld -Wl,--gc-sections -o $@ $(OBJS) -lgcc

$(TARGET): $(ELF)
	$(OBJCOPY) -O binary $< $@
	@python3 -c 'import pathlib; p=pathlib.Path("$@"); d=p.read_bytes(); assert len(d) > 0, "Empty capture binary"; pad=(4-(len(d)%4))%4; d=d+(b"\x00"*pad); p.write_bytes(d) if pad else None; assert len(d) <= $(MAX_BYTES), f"Capture runtime {len(d)} exceeds {$(MAX_BYTES)} B"; print(f"[+] Built $@: {len(d)} / $(MAX_BYTES) bytes ({$(MAX_BYTES)-len(d)} bytes spare in 0x02400000)")'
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
