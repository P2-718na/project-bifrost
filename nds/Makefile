ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment. export DEVKITARM=/opt/devkitpro/devkitARM")
endif

include $(DEVKITARM)/ds_rules

TARGET     := project-bifrost
GAME_TITLE := PROJECT BIFROST;NDS->3DS Native;240p GXFIFO Bridge

ARM9_ELF   := arm9/arm9.elf
ARM7_ELF   := arm7/arm7.elf

.PHONY: all clean arm9_build arm7_build

all: $(TARGET).nds

arm9_build:
	$(MAKE) -C arm9

arm7_build:
	$(MAKE) -C ../arm11_plugin
	$(MAKE) -C arm7

$(TARGET).nds: arm9_build arm7_build
	ndstool -c $@ -9 $(ARM9_ELF) -7 $(ARM7_ELF) -t "$(GAME_TITLE)"
	@echo "[+] Built $@"

clean:
	$(MAKE) -C arm9 clean
	$(MAKE) -C arm7 clean
	rm -f $(TARGET).nds
