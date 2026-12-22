#include <cerrno>
#include <cstdint>
#include <cstring>

#include "config/app_config.hpp"
#include "core/rpc_codec.hpp"
#include "core/status.hpp"
#include "drivers/wifi_driver.hpp"
#include "protocol/rpc_dispatcher.hpp"
#include "protocol/rpc_stream_rx.hpp"
#include "services/camera_service.hpp"
#include "services/config_service.hpp"
#include "services/log_service.hpp"
#include "services/watchdog_service.hpp"
#include "utils/byte_order.hpp"

extern "C" {
#include "include.h"
#include "rtos_pub.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
extern void bk_reboot(void);
}

extern bk::protocol::RpcDispatcher g_dispatcher;
extern bk::drivers::WifiDriver g_wifi;
extern bk::services::CameraService g_camera_svc;
extern bk::services::ConfigService g_config;
extern bk::services::LogService g_log;
extern bk::services::WatchdogService g_watchdog;
extern beken_mutex_t g_rpc_mutex;
extern void bkr1_note_rpc_activity(uint16_t cmd);

namespace {

/* Lock-free SysInfo snapshot updated periodically by supervisor_task so UDP
 * discovery remains responsive even if g_rpc_mutex or rpc_tcp_task wedges. */
volatile uint32_t s_sysinfo_seq = 0u;
uint8_t s_sysinfo_buf[76];
volatile bool s_sysinfo_valid = false;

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

void udp_reply_raw(UdpCtx& u, bk::core::RpcCmd cmd, bk::core::RpcStatus st,
                   uint32_t seq, const uint8_t* payload, uint16_t payload_len) {
    static uint8_t s_txbuf[160];
    size_t out_len = 0u;
    if (bk::core::encode_frame(bk::core::kRpcTypeResp,
                               bk::core::to_u16(cmd),
                               bk::core::to_u16(st),
                               seq,
                               payload,
                               payload_len,
                               nullptr, 0u, 0u,
                               s_txbuf, sizeof(s_txbuf), &out_len) ==
        bk::core::RpcStatus::Ok) {
        (void)udp_send_one(&u, s_txbuf, out_len);
    }
}

bool read_sysinfo_snapshot(uint8_t out[76]) {
    if (!s_sysinfo_valid) return false;
    for (int tries = 0; tries < 4; ++tries) {
        uint32_t s1 = s_sysinfo_seq;
        if ((s1 & 1u) != 0u) continue;
        std::memcpy(out, s_sysinfo_buf, 76u);
        uint32_t s2 = s_sysinfo_seq;
        if (s1 == s2) return true;
    }
    return false;
}

}  // namespace

extern "C" void transport_update_sysinfo_snapshot(const uint8_t data[76]) {
    if (!data) return;
    s_sysinfo_seq = s_sysinfo_seq + 1u; /* odd: write in progress */
    std::memcpy(s_sysinfo_buf, data, 76u);
    s_sysinfo_valid = true;
    s_sysinfo_seq = s_sysinfo_seq + 1u; /* even: consistent */
}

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
        int keepalive = 1;
        struct timeval tv{};
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        lwip_setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        lwip_setsockopt(cli, SOL_SOCKET, SO_KEEPALIVE, &keepalive,
                        sizeof(keepalive));
        lwip_setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        lwip_setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        s_rx.reset();
        g_dispatcher.init_session(s_sess, "tcp", true, tcp_send_all, &cli);
        g_log.printf(bk::core::LogLevel::Info, "[tcp] client connected\r\n");

        int idle_timeouts = 0;
        for (;;) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listen_fd, &rfds);
            FD_SET(cli, &rfds);
            int max_fd = (listen_fd > cli) ? listen_fd : cli;
            struct timeval sel_tv{};
            sel_tv.tv_sec = 5;
            sel_tv.tv_usec = 0;
            int sel_rc = lwip_select(max_fd + 1, &rfds, nullptr, nullptr,
                                     &sel_tv);
            if (sel_rc == 0) {
                if (++idle_timeouts >= 6) { /* 30s idle releases slot */
                    break;
                }
                continue;
            }
            if (sel_rc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (FD_ISSET(listen_fd, &rfds)) {
                g_log.printf(bk::core::LogLevel::Info,
                             "[tcp] new client preempting slot\r\n");
                break;
            }
            if (!FD_ISSET(cli, &rfds)) {
                continue;
            }
            int r = lwip_recv(cli, s_rxbuf, sizeof(s_rxbuf), 0);
            if (r > 0) {
                idle_timeouts = 0;
                size_t off = 0;
                while (off < static_cast<size_t>(r)) {
                    size_t used = 0;
                    bk::core::FrameView view{};
                    if (s_rx.feed(s_rxbuf + off, static_cast<size_t>(r) - off,
                                  &used, view, s_frame, sizeof(s_frame))) {
                        bkr1_note_rpc_activity(view.cmd);
                        g_watchdog.dispatch_enter(rtos_get_time());
                        rtos_lock_mutex(&g_rpc_mutex);
                        g_dispatcher.dispatch_frame(s_sess, s_frame, view);
                        rtos_unlock_mutex(&g_rpc_mutex);
                        g_watchdog.dispatch_exit(rtos_get_time());
                    }
                    if (used == 0u) break;
                    off += used;
                }
            } else if (r == 0) {
                break;
            } else {
                /* Break immediately on fatal socket errors (e.g., ECONNRESET). */
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    break;
                }
                if (++idle_timeouts >= 6) { /* 30s idle releases single slot */
                    break;
                }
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
    struct timeval tv{};
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    lwip_setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
    lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    lwip_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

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
                /* Lock-free fast path: NEVER block discovery or recovery on g_rpc_mutex. */
                if (view.cmd == bk::core::to_u16(bk::core::RpcCmd::Ping)) {
                    uint8_t ts[4];
                    bk::utils::wr32_le(ts, rtos_get_time());
                    udp_reply_raw(u, bk::core::RpcCmd::Ping,
                                  bk::core::RpcStatus::Ok, view.seq, ts,
                                  sizeof(ts));
                    continue;
                }
                if (view.cmd == bk::core::to_u16(bk::core::RpcCmd::SysInfo)) {
                    uint8_t snap[76];
                    if (read_sysinfo_snapshot(snap)) {
                        bk::utils::wr32_le(snap + 24, rtos_get_time());
                        udp_reply_raw(u, bk::core::RpcCmd::SysInfo,
                                      bk::core::RpcStatus::Ok, view.seq, snap,
                                      sizeof(snap));
                        continue;
                    }
                }
                if (view.cmd == bk::core::to_u16(bk::core::RpcCmd::Reboot) &&
                    g_config.config().auth_required == 0u) {
                    udp_reply_raw(u, bk::core::RpcCmd::Reboot,
                                  bk::core::RpcStatus::Ok, view.seq, nullptr,
                                  0u);
                    rtos_delay_milliseconds(200);
                    bk_reboot();
                    continue;
                }

                g_dispatcher.init_session(s_sess, "udp", true, udp_send_one, &u);
                bkr1_note_rpc_activity(view.cmd);
                rtos_lock_mutex(&g_rpc_mutex);
                g_dispatcher.dispatch_frame(s_sess, s_rxbuf, view);
                rtos_unlock_mutex(&g_rpc_mutex);
            }
        }
    }
}

namespace {

volatile bool s_stream_active = false;
volatile bool s_stream_peer_ready = false;
volatile uint32_t s_stream_session_id = 1u;
volatile uint16_t s_stream_interval_ms = 0u;
volatile uint32_t s_stream_ttl_ms = 30000u;
volatile uint32_t s_stream_deadline_ms = 0u;
struct sockaddr_in s_stream_peer{};

void drain_stream_reg_packets(int fd) {
    uint8_t pkt[32];
    for (int i = 0; i < 8; ++i) {
        struct sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        int r = lwip_recvfrom(fd, pkt, sizeof(pkt), MSG_DONTWAIT,
                              reinterpret_cast<struct sockaddr*>(&peer),
                              &plen);
        if (r < 8) break;
        if (pkt[0] == 'B' && pkt[1] == 'K' && pkt[2] == 'U' && pkt[3] == 'S') {
            uint32_t sid = bk::utils::rd32_le(pkt + 4);
            if (s_stream_active && sid == s_stream_session_id) {
                s_stream_peer = peer;
                s_stream_peer_ready = true;
                s_stream_deadline_ms = rtos_get_time() + s_stream_ttl_ms;
            }
        }
    }
}

}  // namespace

extern "C" bool bkr1_cam_stream_start(uint16_t interval_ms, uint16_t ttl_sec,
                                      uint32_t& out_session_id,
                                      uint16_t& out_port) {
    if (ttl_sec == 0u) ttl_sec = 30u;
    if (ttl_sec < 5u) ttl_sec = 5u;
    if (ttl_sec > 120u) ttl_sec = 120u;
    s_stream_peer_ready = false;
    s_stream_session_id = s_stream_session_id + 1u;
    if (s_stream_session_id == 0u) s_stream_session_id = 1u;
    s_stream_interval_ms = interval_ms;
    s_stream_ttl_ms = static_cast<uint32_t>(ttl_sec) * 1000u;
    s_stream_deadline_ms = rtos_get_time() + s_stream_ttl_ms;
    s_stream_active = true;
    out_session_id = s_stream_session_id;
    out_port = bk::config::kDefaultUdpStreamPort;
    return true;
}

extern "C" void bkr1_cam_stream_stop() {
    s_stream_active = false;
    s_stream_peer_ready = false;
}

extern "C" bool bkr1_cam_stream_active() {
    return s_stream_active;
}

extern "C" void cam_udp_stream_task(void*) {
    static constexpr size_t kUdpHdrSize = 16u;
    static constexpr size_t kUdpSliceMax = 1168u;
    static uint8_t s_pkt[kUdpHdrSize + kUdpSliceMax];

    while (!g_wifi.is_ready()) rtos_delay_milliseconds(200);

    int fd = lwip_socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        g_log.printf(bk::core::LogLevel::Error, "[cam_udp] socket failed\r\n");
        rtos_delete_thread(nullptr);
        return;
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(bk::config::kDefaultUdpStreamPort);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (lwip_bind(fd, reinterpret_cast<struct sockaddr*>(&addr),
                  sizeof(addr)) < 0) {
        g_log.printf(bk::core::LogLevel::Error, "[cam_udp] bind:%u failed\r\n",
                     static_cast<unsigned>(bk::config::kDefaultUdpStreamPort));
        lwip_close(fd);
        rtos_delete_thread(nullptr);
        return;
    }
    g_log.printf(bk::core::LogLevel::Info, "[cam_udp] stream ready on :%u\r\n",
                 static_cast<unsigned>(bk::config::kDefaultUdpStreamPort));

    uint32_t frame_id = 0u;
    for (;;) {
        drain_stream_reg_packets(fd);

        if (!s_stream_active) {
            rtos_delay_milliseconds(50);
            continue;
        }
        uint32_t now = rtos_get_time();
        if (static_cast<int32_t>(now - s_stream_deadline_ms) >= 0) {
            s_stream_active = false;
            s_stream_peer_ready = false;
            rtos_delay_milliseconds(50);
            continue;
        }
        if (!s_stream_peer_ready) {
            rtos_delay_milliseconds(20);
            continue;
        }

        uint32_t t_start = rtos_get_time();
        rtos_lock_mutex(&g_rpc_mutex);
        const uint8_t* jpeg = nullptr;
        uint32_t jpeg_len = 0u;
        bk::core::CaptureMeta meta{};
        auto rc = g_camera_svc.capture(jpeg, jpeg_len, &meta);
        if (rc == bk::core::RpcStatus::Ok && jpeg != nullptr &&
            jpeg_len > 0u && jpeg_len <= 65535u) {
            ++frame_id;
            uint32_t off = 0u;
            while (off < jpeg_len && s_stream_active) {
                uint32_t rem = jpeg_len - off;
                uint16_t take = static_cast<uint16_t>(
                    rem > kUdpSliceMax ? kUdpSliceMax : rem);
                uint16_t flags = (off + take >= jpeg_len) ? 1u : 0u;
                s_pkt[0] = 'B';
                s_pkt[1] = 'K';
                s_pkt[2] = 'J';
                s_pkt[3] = 'F';
                bk::utils::wr32_le(s_pkt + 4, frame_id);
                bk::utils::wr16_le(s_pkt + 8, static_cast<uint16_t>(jpeg_len));
                bk::utils::wr16_le(s_pkt + 10, static_cast<uint16_t>(off));
                bk::utils::wr16_le(s_pkt + 12, take);
                bk::utils::wr16_le(s_pkt + 14, flags);
                std::memcpy(s_pkt + kUdpHdrSize, jpeg + off, take);
                (void)lwip_sendto(
                    fd, s_pkt, kUdpHdrSize + take, 0,
                    reinterpret_cast<const struct sockaddr*>(&s_stream_peer),
                    sizeof(s_stream_peer));
                off += take;
            }
        }
        rtos_unlock_mutex(&g_rpc_mutex);

        uint16_t interval = s_stream_interval_ms;
        if (interval > 0u) {
            uint32_t elapsed = rtos_get_time() - t_start;
            while (elapsed < interval && s_stream_active) {
                uint32_t step = interval - elapsed;
                if (step > 20u) step = 20u;
                rtos_delay_milliseconds(step);
                drain_stream_reg_packets(fd);
                elapsed = rtos_get_time() - t_start;
            }
        } else {
            rtos_delay_milliseconds(5);
        }
    }
}
