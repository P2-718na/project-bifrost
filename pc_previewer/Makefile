# Project Bifrost — Zero-Dependency 400x240 PC OpenGL 1.1 Previewer
# Supports Windows native (MinGW gcc + Win32/WGL) and Linux/WSL (gcc + X11/GLX).

CFLAGS  := -std=c99 -O2 -Wall -Wextra -Werror -I../common/include -Isrc

SRCS := \
	src/main.c \
	src/bifrost_gl_renderer.c \
	src/vram_source.c \
	../common/src/bifrost_protocol.c \
	../common/src/bifrost_gxfifo.c \
	../common/src/bifrost_texture.c \
	../common/src/bifrost_dl_cache.c \
	../common/src/bifrost_demo_scene.c

ifeq ($(OS),Windows_NT)
	CC      := gcc
	TARGET  := bifrost_preview.exe
	LDFLAGS := -lopengl32 -lgdi32 -luser32 -lwinmm -lws2_32 -lm
else
	CC      ?= gcc
	TARGET  := bifrost_preview
	LDFLAGS := -lGL -lX11 -lm
endif

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS) src/bifrost_gl_renderer.h src/vram_source.h
	$(CC) $(CFLAGS) $(SRCS) $(LDFLAGS) -o $(TARGET)

clean:
	rm -f bifrost_preview bifrost_preview.exe
