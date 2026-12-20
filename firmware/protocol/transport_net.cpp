#include <cstdint>
#include <cstring>

#include "config/app_config.hpp"
#include "drivers/wifi_driver.hpp"
#include "protocol/rpc_dispatcher.hpp"
#include "protocol/rpc_stream_rx.hpp"
#include "services/config_service.hpp"
#include "services/log_service.hpp"

extern "C" {
#include "include.h"
#include "rtos_pub.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
extern void bk_reboot(void);
}

extern bk::protocol::RpcDispatcher g_dispatcher;
extern bk::drivers::WifiDriver g_wifi;
extern bk::services::ConfigService g_config;
extern bk::services::LogService g_log;
extern beken_mutex_t g_rpc_mutex;

namespace {

bool tcp_send_all(void* ctx, const uint8_t* frame, size_t len) {
    int fd = *reinterpret_cast<int*>(ctx);
    size_t sent = 0;
    while (sent < len) {
        int r = lwip_send(fd, frame + sent, len - sent, 0);
        if (r <= 0) return false;
        sent += static_cast<size_t>(r);
    }
    return true;
}

struct UdpCtx {
    int fd;
    struct sockaddr_in peer;
    socklen_t plen;
};

bool udp_send_one(void* ctx, const uint8_t* frame, size_t len) {
    auto* u = reinterpret_cast<UdpCtx*>(ctx);
    int r = lwip_sendto(u->fd, frame, len, 0,
                        reinterpret_cast<struct sockaddr*>(&u->peer), u->plen);
    return r == static_cast<int>(len);
}

}  // namespace

extern "C" void rpc_tcp_task(void*) {
    static bk::protocol::RpcStreamRx s_rx;
    static uint8_t s_frame[bk::core::kRpcMaxFrameBytes];
    static uint8_t s_rxbuf[512];
    static bk::protocol::RpcSession s_sess;

    while (!g_wifi.is_ready()) rtos_delay_milliseconds(200);

    uint16_t port = g_config.config().rpc_port;
    if (port == 0u) port = bk::config::kDefaultTcpPort;

    int listen_fd = lwip_socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        g_log.printf(bk::core::LogLevel::Error, "[tcp] socket failed\r\n");
        rtos_delete_thread(nullptr);
        return;
    }
    int opt = 1;
    lwip_setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (lwip_bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr),
                  sizeof(addr)) < 0 ||
        lwip_listen(listen_fd, 2) < 0) {
        g_log.printf(bk::core::LogLevel::Error, "[tcp] bind/listen:%u failed\r\n",
                     static_cast<unsigned>(port));
        lwip_close(listen_fd);
        rtos_delete_thread(nullptr);
        return;
    }
    g_log.printf(bk::core::LogLevel::Info, "[tcp] RPC v1 C++ listening on :%u\r\n",
                 static_cast<unsigned>(port));

    for (;;) {
        struct sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        int cli = lwip_accept(listen_fd,
                              reinterpret_cast<struct sockaddr*>(&peer), &plen);
        if (cli < 0) {
            rtos_delay_milliseconds(50);
            continue;
        }
        int nodelay = 1;
        struct timeval tv{};
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        lwip_setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        lwip_setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        s_rx.reset();
        g_dispatcher.init_session(s_sess, "tcp", true, tcp_send_all, &cli);
        g_log.printf(bk::core::LogLevel::Info, "[tcp] client connected\r\n");

        for (;;) {
            int r = lwip_recv(cli, s_rxbuf, sizeof(s_rxbuf), 0);
            if (r > 0) {
                size_t off = 0;
                while (off < static_cast<size_t>(r)) {
                    size_t used = 0;
                    bk::core::FrameView view{};
                    if (s_rx.feed(s_rxbuf + off, static_cast<size_t>(r) - off,
                                  &used, view, s_frame, sizeof(s_frame))) {
                        rtos_lock_mutex(&g_rpc_mutex);
                        g_dispatcher.dispatch_frame(s_sess, s_frame, view);
                        rtos_unlock_mutex(&g_rpc_mutex);
                    }
                    if (used == 0u) break;
                    off += used;
                }
            } else if (r == 0) {
                break;
            }
            if (g_dispatcher.take_pending_reboot()) {
                lwip_close(cli);
                rtos_delay_milliseconds(300);
                bk_reboot();
            }
        }
        lwip_close(cli);
        g_log.printf(bk::core::LogLevel::Info, "[tcp] client closed\r\n");
    }
}

extern "C" void rpc_udp_task(void*) {
    static uint8_t s_rxbuf[bk::core::kRpcMaxFrameBytes];
    static bk::protocol::RpcSession s_sess;

    while (!g_wifi.is_ready()) rtos_delay_milliseconds(200);

    uint16_t port = bk::config::kDefaultUdpPort;
    int fd = lwip_socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        g_log.printf(bk::core::LogLevel::Error, "[udp] socket failed\r\n");
        rtos_delete_thread(nullptr);
        return;
    }
    int bcast = 1;
    lwip_setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (lwip_bind(fd, reinterpret_cast<struct sockaddr*>(&addr),
                  sizeof(addr)) < 0) {
        g_log.printf(bk::core::LogLevel::Error, "[udp] bind:%u failed\r\n",
                     static_cast<unsigned>(port));
        lwip_close(fd);
        rtos_delete_thread(nullptr);
        return;
    }
    g_log.printf(bk::core::LogLevel::Info, "[udp] discovery on :%u\r\n",
                 static_cast<unsigned>(port));

    for (;;) {
        UdpCtx u{};
        u.fd = fd;
        u.plen = sizeof(u.peer);
        int r = lwip_recvfrom(fd, s_rxbuf, sizeof(s_rxbuf), 0,
                              reinterpret_cast<struct sockaddr*>(&u.peer),
                              &u.plen);
        if (r > 0) {
            bk::core::FrameView view{};
            if (bk::core::decode_frame(s_rxbuf, static_cast<size_t>(r), nullptr,
                                       0u, 0u, &view, false) ==
                bk::core::RpcStatus::Ok) {
                g_dispatcher.init_session(s_sess, "udp", true, udp_send_one, &u);
                rtos_lock_mutex(&g_rpc_mutex);
                g_dispatcher.dispatch_frame(s_sess, s_rxbuf, view);
                rtos_unlock_mutex(&g_rpc_mutex);
            }
        }
    }
}
