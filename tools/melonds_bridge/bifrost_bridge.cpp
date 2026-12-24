#include "bifrost_bridge.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using bifrost_sock_t = SOCKET;
static constexpr bifrost_sock_t BIFROST_INVALID_SOCK = INVALID_SOCKET;
static inline void bifrost_close_sock(bifrost_sock_t s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
using bifrost_sock_t = int;
static constexpr bifrost_sock_t BIFROST_INVALID_SOCK = -1;
static inline void bifrost_close_sock(bifrost_sock_t s) { close(s); }
#endif

namespace {

constexpr uint32_t kVramBytes = 256u * 192u * 2u; /* 98,304 B exact */
constexpr uint32_t kReconnectIntervalFrames = 30u;

constexpr uint16_t kSyncPattern[8] = {
    0x7FFFu, 0x001Fu, 0x03E0u, 0x7C00u,
    0x03FFu, 0x7C1Fu, 0x7FE0u, 0x5294u
};

struct BridgeState {
    bool initialized = false;
    bool enabled = false;
    bool wsa_started = false;
    char host[128] = "127.0.0.1";
    uint16_t port = 19400u;
    bifrost_sock_t sock = BIFROST_INVALID_SOCK;
    uint32_t frame_counter = 0u;
    uint32_t next_retry_frame = 0u;
    uint8_t send_buf[4u + kVramBytes];
};

BridgeState g_state;

void bridge_init_once() {
    if (g_state.initialized) return;
    g_state.initialized = true;

    const char *env_host = std::getenv("BIFROST_TCP_HOST");
    if (env_host && env_host[0] != '\0') {
        std::snprintf(g_state.host, sizeof(g_state.host), "%s", env_host);
    }

    const char *env_port = std::getenv("BIFROST_TCP_PORT");
    if (env_port && env_port[0] != '\0') {
        int p = std::atoi(env_port);
        if (p <= 0 || p > 65535) {
            g_state.enabled = false;
            return;
        }
        g_state.port = static_cast<uint16_t>(p);
    }

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        g_state.enabled = false;
        return;
    }
    g_state.wsa_started = true;
#endif

    g_state.enabled = true;
}

void bridge_disconnect() {
    if (g_state.sock != BIFROST_INVALID_SOCK) {
        bifrost_close_sock(g_state.sock);
        g_state.sock = BIFROST_INVALID_SOCK;
    }
    g_state.next_retry_frame = g_state.frame_counter + kReconnectIntervalFrames;
}

bool bridge_connect() {
    if (g_state.sock != BIFROST_INVALID_SOCK) return true;
    if (g_state.frame_counter < g_state.next_retry_frame) return false;

    char port_str[16];
    std::snprintf(port_str, sizeof(port_str), "%u", static_cast<unsigned>(g_state.port));

    struct addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = nullptr;
    if (getaddrinfo(g_state.host, port_str, &hints, &res) != 0 || !res) {
        g_state.next_retry_frame = g_state.frame_counter + kReconnectIntervalFrames;
        return false;
    }

    bifrost_sock_t s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == BIFROST_INVALID_SOCK) {
        freeaddrinfo(res);
        g_state.next_retry_frame = g_state.frame_counter + kReconnectIntervalFrames;
        return false;
    }

    int one = 1;
#ifdef _WIN32
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));
#else
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#endif

    if (connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen)) != 0) {
        bifrost_close_sock(s);
        freeaddrinfo(res);
        g_state.next_retry_frame = g_state.frame_counter + kReconnectIntervalFrames;
        return false;
    }

    freeaddrinfo(res);
    g_state.sock = s;
    std::fprintf(stderr, "[bifrost] Connected to %s:%u\n", g_state.host, static_cast<unsigned>(g_state.port));
    return true;
}

bool has_bifrost_sync_bar(const uint8_t *vram_a) {
    for (size_t i = 0; i < 8; i++) {
        uint16_t px = static_cast<uint16_t>(vram_a[i * 2]) |
                      static_cast<uint16_t>(static_cast<uint16_t>(vram_a[i * 2 + 1]) << 8u);
        if ((px & 0x7FFFu) != kSyncPattern[i]) {
            return false;
        }
    }
    return true;
}

bool send_all(bifrost_sock_t s, const uint8_t *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int n = send(s, reinterpret_cast<const char *>(data + sent), static_cast<int>(len - sent), 0);
#elif defined(MSG_NOSIGNAL)
        ssize_t n = send(s, data + sent, len - sent, MSG_NOSIGNAL);
#else
        ssize_t n = send(s, data + sent, len - sent, 0);
#endif
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

void bifrost_bridge_on_frame(uint32_t dispcnt_a, const uint8_t *vram_a) {
    g_state.frame_counter++;

    /* Fast path: Engine A must be in MODE_FB0 (display mode 2, VRAM bank A = 0) */
    if (((dispcnt_a >> 16u) & 0xFu) != 0x2u || !vram_a) {
        return;
    }

    /* Fast path: require BFR1 8-pixel RGB555 calibration sync bar */
    if (!has_bifrost_sync_bar(vram_a)) {
        return;
    }

    bridge_init_once();
    if (!g_state.enabled) {
        return;
    }

    if (!bridge_connect()) {
        return;
    }

    g_state.send_buf[0] = static_cast<uint8_t>(kVramBytes & 0xFFu);
    g_state.send_buf[1] = static_cast<uint8_t>((kVramBytes >> 8u) & 0xFFu);
    g_state.send_buf[2] = static_cast<uint8_t>((kVramBytes >> 16u) & 0xFFu);
    g_state.send_buf[3] = static_cast<uint8_t>((kVramBytes >> 24u) & 0xFFu);
    std::memcpy(g_state.send_buf + 4u, vram_a, kVramBytes);

    if (!send_all(g_state.sock, g_state.send_buf, sizeof(g_state.send_buf))) {
        std::fprintf(stderr, "[bifrost] Disconnected from %s:%u\n", g_state.host, static_cast<unsigned>(g_state.port));
        bridge_disconnect();
    }
}

bool bifrost_bridge_ext_ram_enabled(void) {
    static bool checked = false;
    static bool enabled = false;
    if (!checked) {
        checked = true;
        const char *env = std::getenv("BIFROST_EXT_RAM");
        if (env && env[0] == '1' && env[1] == '\0') {
            enabled = true;
            std::fprintf(stderr, "[bifrost] Extended RAM enabled (16 MB Main RAM, 134 MHz ARM9)\n");
        }
    }
    return enabled;
}
