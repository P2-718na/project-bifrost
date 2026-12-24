#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "vram_source.h"
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
typedef SOCKET bifrost_sock_t;
#define BIFROST_INVALID_SOCK ((bifrost_sock_t)INVALID_SOCKET)
#define bifrost_close_sock(s) closesocket((bifrost_sock_t)(s))
static bool sock_would_block(void) {
    int err = WSAGetLastError();
    return (err == WSAEWOULDBLOCK || err == WSAEINTR);
}
static bool sock_set_nonblock(bifrost_sock_t s) {
    u_long mode = 1u;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
}
#else
typedef int bifrost_sock_t;
#define BIFROST_INVALID_SOCK ((bifrost_sock_t)-1)
#define bifrost_close_sock(s) close((bifrost_sock_t)(s))
static bool sock_would_block(void) {
    return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
}
static bool sock_set_nonblock(bifrost_sock_t s) {
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
#endif

static void reset_source_base(BifrostVramSource *src, BifrostVramSourceKind kind) {
    memset(src, 0, sizeof(*src));
    src->kind = kind;
    src->listen_sock = (intptr_t)BIFROST_INVALID_SOCK;
    src->client_sock = (intptr_t)BIFROST_INVALID_SOCK;
}

void bifrost_src_init_demo(BifrostVramSource *src) {
    if (!src) return;
    reset_source_base(src, BIFROST_SRC_DEMO);
    snprintf(src->label, sizeof(src->label), "DEMO");
}

bool bifrost_src_init_file(BifrostVramSource *src, const char *path) {
    if (!src || !path) return false;
    reset_source_base(src, BIFROST_SRC_FILE);

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "[src] Failed to open VRAM file: %s\n", path);
        return false;
    }

    memset(src->last_vram, 0, sizeof(src->last_vram));
    size_t nread = fread(src->last_vram, 1, BIFROST_VRAM_BYTE_SIZE, fp);
    fclose(fp);

    if (nread == 0u) {
        fprintf(stderr, "[src] VRAM file is empty: %s\n", path);
        return false;
    }

    src->has_frame = true;
    snprintf(src->label, sizeof(src->label), "FILE(%luB)", (unsigned long)nread);
    return true;
}

bool bifrost_src_init_tcp(BifrostVramSource *src, uint16_t port) {
    if (!src || port == 0u) return false;
    reset_source_base(src, BIFROST_SRC_TCP);
    src->tcp_port = port;

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "[tcp] WSAStartup failed\n");
        return false;
    }
    src->wsa_started = true;
#endif

    bifrost_sock_t ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls == BIFROST_INVALID_SOCK) {
        fprintf(stderr, "[tcp] socket() failed\n");
        bifrost_src_shutdown(src);
        return false;
    }

    int opt = 1;
#ifdef _WIN32
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));
#else
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#endif

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(ls, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0) {
        fprintf(stderr, "[tcp] bind(127.0.0.1:%u) failed\n", (unsigned)port);
        bifrost_close_sock(ls);
        bifrost_src_shutdown(src);
        return false;
    }

    if (listen(ls, 2) != 0) {
        fprintf(stderr, "[tcp] listen() failed\n");
        bifrost_close_sock(ls);
        bifrost_src_shutdown(src);
        return false;
    }

    if (!sock_set_nonblock(ls)) {
        fprintf(stderr, "[tcp] failed to set non-blocking listen socket\n");
        bifrost_close_sock(ls);
        bifrost_src_shutdown(src);
        return false;
    }

    src->listen_sock = (intptr_t)ls;
    snprintf(src->label, sizeof(src->label), "TCP:%u", (unsigned)port);
    fprintf(stderr, "[tcp] Listening on 127.0.0.1:%u for VRAM_A frames\n", (unsigned)port);
    return true;
}

void bifrost_src_shutdown(BifrostVramSource *src) {
    if (!src) return;
    if ((bifrost_sock_t)src->client_sock != BIFROST_INVALID_SOCK) {
        bifrost_close_sock(src->client_sock);
        src->client_sock = (intptr_t)BIFROST_INVALID_SOCK;
    }
    if ((bifrost_sock_t)src->listen_sock != BIFROST_INVALID_SOCK) {
        bifrost_close_sock(src->listen_sock);
        src->listen_sock = (intptr_t)BIFROST_INVALID_SOCK;
    }
#ifdef _WIN32
    if (src->wsa_started) {
        WSACleanup();
        src->wsa_started = false;
    }
#endif
}

static void tcp_drop_client(BifrostVramSource *src) {
    if ((bifrost_sock_t)src->client_sock != BIFROST_INVALID_SOCK) {
        bifrost_close_sock(src->client_sock);
        src->client_sock = (intptr_t)BIFROST_INVALID_SOCK;
    }
    src->hdr_got = 0u;
    src->expected_len = 0u;
    src->payload_got = 0u;
}

static bool tcp_poll(BifrostVramSource *src) {
    bool updated = false;

    if ((bifrost_sock_t)src->client_sock == BIFROST_INVALID_SOCK &&
        (bifrost_sock_t)src->listen_sock != BIFROST_INVALID_SOCK) {
        struct sockaddr_in caddr;
        socklen_t clen = (socklen_t)sizeof(caddr);
        bifrost_sock_t cs = accept((bifrost_sock_t)src->listen_sock, (struct sockaddr *)&caddr, &clen);
        if (cs != BIFROST_INVALID_SOCK) {
            if (!sock_set_nonblock(cs)) {
                bifrost_close_sock(cs);
            } else {
                src->client_sock = (intptr_t)cs;
                src->hdr_got = 0u;
                src->expected_len = 0u;
                src->payload_got = 0u;
            }
        }
    }

    if ((bifrost_sock_t)src->client_sock == BIFROST_INVALID_SOCK) {
        return false;
    }

    bifrost_sock_t cs = (bifrost_sock_t)src->client_sock;
    for (;;) {
        if (src->hdr_got < 4u) {
            size_t need = 4u - src->hdr_got;
#ifdef _WIN32
            int n = recv(cs, (char *)(src->hdr_buf + src->hdr_got), (int)need, 0);
#else
            ssize_t n = recv(cs, src->hdr_buf + src->hdr_got, need, 0);
#endif
            if (n > 0) {
                src->hdr_got += (size_t)n;
                if (src->hdr_got == 4u) {
                    uint32_t len = ((uint32_t)src->hdr_buf[0]) |
                                   ((uint32_t)src->hdr_buf[1] << 8u) |
                                   ((uint32_t)src->hdr_buf[2] << 16u) |
                                   ((uint32_t)src->hdr_buf[3] << 24u);
                    if (len == 0u || len > BIFROST_VRAM_BYTE_SIZE) {
                        fprintf(stderr, "[tcp] Invalid frame length %u, dropping client\n", (unsigned)len);
                        tcp_drop_client(src);
                        break;
                    }
                    src->expected_len = len;
                    src->payload_got = 0u;
                }
            } else if (n == 0) {
                tcp_drop_client(src);
                break;
            } else {
                if (!sock_would_block()) {
                    tcp_drop_client(src);
                }
                break;
            }
        } else {
            size_t need = (size_t)src->expected_len - src->payload_got;
#ifdef _WIN32
            int n = recv(cs, (char *)(src->payload_buf + src->payload_got), (int)need, 0);
#else
            ssize_t n = recv(cs, src->payload_buf + src->payload_got, need, 0);
#endif
            if (n > 0) {
                src->payload_got += (size_t)n;
                if (src->payload_got == (size_t)src->expected_len) {
                    memcpy(src->last_vram, src->payload_buf, src->expected_len);
                    if (src->expected_len < BIFROST_VRAM_BYTE_SIZE) {
                        memset(((uint8_t *)src->last_vram) + src->expected_len,
                               0, BIFROST_VRAM_BYTE_SIZE - src->expected_len);
                    }
                    src->has_frame = true;
                    src->tcp_frames_rx++;
                    src->hdr_got = 0u;
                    src->expected_len = 0u;
                    src->payload_got = 0u;
                    updated = true;
                    break;
                }
            } else if (n == 0) {
                tcp_drop_client(src);
                break;
            } else {
                if (!sock_would_block()) {
                    tcp_drop_client(src);
                }
                break;
            }
        }
    }

    return updated;
}

bool bifrost_src_get_frame(
    BifrostVramSource *src,
    BifrostDemoSceneId scene_id,
    float angle_deg,
    BifrostAspectMode aspect,
    uint32_t frame_id,
    uint16_t *out_vram,
    bool *out_updated
) {
    if (!src || !out_vram) return false;
    if (out_updated) *out_updated = false;

    if (src->kind == BIFROST_SRC_DEMO) {
        size_t word_len = bifrost_build_demo_scene(
            src->tx_words, sizeof(src->tx_words) / sizeof(src->tx_words[0]),
            scene_id, angle_deg
        );
        uint16_t flags = BIFROST_FLAG_FRAME_END;
        if (aspect == BIFROST_ASPECT_PILLARBOX_320x240) {
            flags |= BIFROST_FLAG_PILLARBOX_4_3;
        } else {
            flags |= BIFROST_FLAG_WIDESCREEN_15_9;
        }

        memset(out_vram, 0, BIFROST_VRAM_BYTE_SIZE);
        BifrostStatus st;
        if (scene_id == BIFROST_SCENE_TEXTURED_GALLERY ||
            scene_id == BIFROST_SCENE_LIT_SHOWCASE) {
            size_t delta_len = bifrost_build_demo_tex_delta(
                src->tex_delta_buf, sizeof(src->tex_delta_buf)
            );
            size_t boff = 0u;
            if (delta_len > 0u) {
                boff = bifrost_bundle_append(
                    src->bundle_buf, sizeof(src->bundle_buf), boff,
                    BIFROST_PKT_TEX_DELTA, 0u,
                    src->tex_delta_buf, (uint16_t)delta_len
                );
            }
            if (boff == 0u && delta_len > 0u) {
                return false;
            }
            boff = bifrost_bundle_append(
                src->bundle_buf, sizeof(src->bundle_buf), boff,
                BIFROST_PKT_GXFIFO, 0u,
                src->tx_words, (uint16_t)(word_len * sizeof(uint32_t))
            );
            if (boff == 0u) {
                return false;
            }
            st = bifrost_encode_vram_frame(
                out_vram,
                BIFROST_PKT_BUNDLE,
                flags,
                frame_id,
                src->bundle_buf,
                (uint16_t)boff
            );
        } else {
            st = bifrost_encode_vram_frame(
                out_vram,
                BIFROST_PKT_GXFIFO,
                flags,
                frame_id,
                src->tx_words,
                (uint16_t)(word_len * sizeof(uint32_t))
            );
        }
        if (st != BIFROST_OK) {
            return false;
        }

        /* Simulate DS MODE_FB0 -> LGYFB1 bit-15 stripping */
        for (size_t i = 0; i < BIFROST_VRAM_PIXELS; i++) {
            out_vram[i] &= 0x7FFFu;
        }
        memcpy(src->last_vram, out_vram, BIFROST_VRAM_BYTE_SIZE);
        src->has_frame = true;
        if (out_updated) *out_updated = true;
        return true;
    }

    if (src->kind == BIFROST_SRC_FILE) {
        if (!src->has_frame) return false;
        memcpy(out_vram, src->last_vram, BIFROST_VRAM_BYTE_SIZE);
        if (out_updated) *out_updated = (frame_id == 0u);
        return true;
    }

    if (src->kind == BIFROST_SRC_TCP) {
        bool updated = tcp_poll(src);
        if (!src->has_frame) return false;
        memcpy(out_vram, src->last_vram, BIFROST_VRAM_BYTE_SIZE);
        if (out_updated) *out_updated = updated;
        return true;
    }

    return false;
}

void bifrost_sim_vram_to_morton_rgba8(
    const uint16_t *vram_rgb555,
    uint32_t *out_morton_rgba8
) {
    static const uint8_t morton_x[8] = { 0u, 1u, 4u, 5u, 16u, 17u, 20u, 21u };
    if (!vram_rgb555 || !out_morton_rgba8) return;

    for (size_t idx = 0; idx < BIFROST_VRAM_PIXELS; idx++) {
        uint16_t p = vram_rgb555[idx];
        uint32_t r5 = (uint32_t)(p & 0x1Fu);
        uint32_t g5 = (uint32_t)((p >> 5u) & 0x1Fu);
        uint32_t b5 = (uint32_t)((p >> 10u) & 0x1Fu);
        uint32_t r6 = r5 << 1u;
        uint32_t g6 = g5 << 1u;
        uint32_t b6 = b5 << 1u;
        uint32_t r8 = (r6 << 2u) | (r6 >> 4u);
        uint32_t g8 = (g6 << 2u) | (g6 >> 4u);
        uint32_t b8 = (b6 << 2u) | (b6 >> 4u);
        uint32_t rgba8 = (r8 << 24u) | (g8 << 16u) | (b8 << 8u) | 0xFFu;

        size_t x = idx & 0xFFu;
        size_t y = idx >> 8u;
        size_t tile_idx = ((y >> 3u) << 5u) | (x >> 3u);
        size_t morton = (size_t)morton_x[x & 7u] | ((size_t)morton_x[y & 7u] << 1u);
        out_morton_rgba8[(tile_idx << 6u) | morton] = rgba8;
    }
}
