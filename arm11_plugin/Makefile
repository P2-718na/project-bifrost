CROSS   ?= arm-none-eabi-
AS      := $(CROSS)as
LD      := $(CROSS)ld
OBJCOPY := $(CROSS)objcopy
OBJDUMP := $(CROSS)objdump

BUILD_DIR := build
TARGET    := $(BUILD_DIR)/arm11_plugin.bin
ELF       := $(BUILD_DIR)/arm11_plugin.elf
OBJ       := $(BUILD_DIR)/plugin.o
HEADER    := ../common/include/bifrost_arm11_blob.h

.PHONY: all clean disasm

all: $(TARGET) $(HEADER)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(OBJ): src/plugin.s | $(BUILD_DIR)
	$(AS) -march=armv6k -o $@ $<

$(ELF): $(OBJ) linker.ld
	$(LD) -T linker.ld -o $@ $(OBJ)

$(TARGET): $(ELF)
	$(OBJCOPY) -O binary $< $@
	@python3 -c 'import struct; d=open("$@","rb").read(); sz=struct.unpack_from("<I",d,0x7C)[0]; assert sz==0x1000 and (sz&0xFFF)==0 and len(d)<=4096, f"Bad plugin size header {sz:#x} or len {len(d)}"; print(f"[+] Built $@: {len(d)} bytes (0x7C size header = {sz:#x}, fits in 4KB code page)")'

$(HEADER): $(TARGET)
	@python3 -c 'd=open("$<","rb").read(); cols=", ".join(f"0x{b:02X}" for b in d); open("$@","w").write(f"/* Auto-generated from arm11_plugin.bin ({len(d)} bytes) */\n#ifndef BIFROST_ARM11_BLOB_H\n#define BIFROST_ARM11_BLOB_H\n#include <stdint.h>\nstatic const uint8_t g_bifrost_arm11_plugin[{len(d)}] = {{ {cols} }};\n#endif\n"); print(f"[+] Generated $@ ({len(d)} bytes)")'

disasm: $(ELF)
	$(OBJDUMP) -d $(ELF)

clean:
	rm -rf $(BUILD_DIR) $(HEADER)
