CROSS   ?= arm-none-eabi-
AS      := $(CROSS)as
LD      := $(CROSS)ld
OBJCOPY := $(CROSS)objcopy
OBJDUMP := $(CROSS)objdump

BUILD_DIR := build
TARGET    := $(BUILD_DIR)/arm11_plugin.bin
ELF       := $(BUILD_DIR)/arm11_plugin.elf
OBJ       := $(BUILD_DIR)/plugin.o
MAX_BYTES := 644

.PHONY: all clean disasm

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(OBJ): src/plugin.s | $(BUILD_DIR)
	$(AS) -march=armv6k -o $@ $<

$(ELF): $(OBJ) linker.ld
	$(LD) -T linker.ld -o $@ $(OBJ)

$(TARGET): $(ELF)
	$(OBJCOPY) -O binary $< $@
	@python3 -c 'd=open("$@","rb").read(); assert 0 < len(d) <= $(MAX_BYTES), f"Plugin size {len(d)} exceeds cave limit $(MAX_BYTES)"; print(f"[+] Built $@: {len(d)} / $(MAX_BYTES) bytes ({$(MAX_BYTES)-len(d)} bytes spare in TwlBg .text cave)")'

disasm: $(ELF)
	$(OBJDUMP) -d $(ELF)

clean:
	rm -rf $(BUILD_DIR)
