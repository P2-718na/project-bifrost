# Project Bifrost — Top-Level Build Orchestrator
#
# Targets that run on ANY machine with gcc + python3 + arm-none-eabi-binutils:
#   make test        - Compile & run C99 host unit tests + verify TwlBg.cxi BLZ if present
#   make arm11       - Assemble freestanding Thumb-1 ARM11 RTCom plugin (.text cave)
#   make twlbg       - Embed arm11_plugin.bin into dumps/TwlBg*.cxi if present
#
# Targets requiring devkitPro (DEVKITARM=/opt/devkitpro/devkitARM):
#   make nds         - Build dual-CPU NDS ROM (nds/project-bifrost.nds)
#   make ctr         - Build standalone 3DS 400x240 harness (ctr_harness/ctr_harness.3dsx)
#   make all         - Run host tests, build arm11 + TwlBg CXIs, and build nds + ctr if DEVKITARM is set

DEVKITPRO ?= /opt/devkitpro
ifneq ($(wildcard $(DEVKITPRO)/devkitARM),)
    export DEVKITPRO
    export DEVKITARM ?= $(DEVKITPRO)/devkitARM
endif

.PHONY: all test arm11 arm11_renderer nds_capture twlbg pc_previewer nds ctr melonds melonds-unpatch deploy clean

all: test arm11 arm11_renderer twlbg
ifneq ($(strip $(DEVKITARM)),)
	$(MAKE) nds
	$(MAKE) ctr
else
	@echo "----------------------------------------------------------------------"
	@echo "[i] Host tests & ARM11 RTCom plugin built successfully."
	@echo "[i] DEVKITARM not found at $(DEVKITPRO)/devkitARM on this machine;"
	@echo "    install devkitPro (nds-dev + 3ds-dev) and run 'make nds ctr' to"
	@echo "    produce project-bifrost.nds and ctr_harness.3dsx."
	@echo "----------------------------------------------------------------------"
endif

test:
	gcc -std=c99 -O2 -Wall -Wextra -Werror -Icommon/include \
		common/src/bifrost_protocol.c \
		common/src/bifrost_gxfifo.c \
		common/src/bifrost_texture.c \
		common/src/bifrost_dl_cache.c \
		common/src/bifrost_demo_scene.c \
		tests/test_runner.c \
		-lm -o tests/test_runner
	./tests/test_runner
	@if [ -f dumps/TwlBg.cxi ]; then \
		python3 tools/twlbg_tool.py info dumps/TwlBg.cxi; \
	fi
	@if [ -f dumps/TwlBg_n3ds.cxi ]; then \
		python3 tools/twlbg_tool.py info dumps/TwlBg_n3ds.cxi; \
	fi

arm11:
	$(MAKE) -C arm11_plugin

arm11_renderer:
	$(MAKE) -C arm11_renderer

nds_capture:
	$(MAKE) -C nds_capture

twlbg: arm11 arm11_renderer
	@if [ -f dumps/TwlBg_n3ds.cxi ]; then \
		python3 tools/twlbg_tool.py embed-inner dumps/TwlBg_n3ds.cxi arm11_plugin/build/arm11_plugin.bin dumps/TwlBg_n3ds_bifrost.cxi --renderer arm11_renderer/build/arm11_renderer.bin; \
	fi
	@if [ -f dumps/TwlBg.cxi ]; then \
		python3 tools/twlbg_tool.py embed-plugin dumps/TwlBg.cxi arm11_plugin/build/arm11_plugin.bin dumps/TwlBg_bifrost.cxi; \
	fi

nds:
	$(MAKE) -C nds

ctr:
	$(MAKE) -C ctr_harness

pc_previewer:
	$(MAKE) -C pc_previewer

melonds:
	bash tools/build_melonds.sh

melonds-unpatch:
	@if [ -d external/melonDS/.git ]; then \
		git -C external/melonDS checkout -- src/CMakeLists.txt src/GPU.cpp src/NDS.cpp; \
	fi

deploy:
	python3 tools/deploy_sd.py $(if $(SD),--sd "$(SD)") $(if $(TWLBG),--twlbg "$(TWLBG)",$(if $(or $(wildcard dumps/TwlBg_n3ds_bifrost.cxi),$(wildcard dumps/TwlBg_n3ds.cxi)),--twlbg-n3ds))

clean:
	rm -f tests/test_runner tests/test_runner.exe
	$(MAKE) -C arm11_plugin clean
	$(MAKE) -C arm11_renderer clean
	$(MAKE) -C nds_capture clean
	$(MAKE) -C pc_previewer clean
	@if [ -n "$(DEVKITARM)" ]; then \
		$(MAKE) -C nds clean; \
		$(MAKE) -C ctr_harness clean; \
	fi
