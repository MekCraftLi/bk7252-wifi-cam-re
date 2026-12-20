#include "rpc_dispatch.h"
#include "rpc_stream_rx.h"
#include "bk_config.h"
#include "bk_log_sink.h"
#include "bk_wifi_mgr.h"
#include <string.h>

#include "include.h"
#include "rtos_pub.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

extern beken_mutex_t g_rpc_dispatch_mutex;

static int tcp_send_all(void *ctx, const uint8_t *frame, size_t len)
{
    int fd = *(int *)ctx;
    size_t sent = 0;
    while (sent < len) {
        int r = lwip_send(fd, frame + sent, len - sent, 0);
        if (r <= 0)
            return -1;
        sent += (size_t)r;
    }
    return 0;
}

typedef struct {
    int fd;
    struct sockaddr_in peer;
    socklen_t peer_len;
} udp_ctx_t;

static int udp_send_one(void *ctx, const uint8_t *frame, size_t len)
{
    udp_ctx_t *uc = (udp_ctx_t *)ctx;
    int r = lwip_sendto(uc->fd, frame, len, 0,
                        (struct sockaddr *)&uc->peer, uc->peer_len);
    return (r == (int)len) ? 0 : -1;
}

void rpc_udp_task(void *arg)
{
    static uint8_t buf[RPC_MAX_FRAME_SIZE];
    int fd;
    struct sockaddr_in addr;
    uint16_t port = bk_config_get()->rpc_port;
    (void)arg;

    while (!bk_wifi_mgr_is_ready())
        rtos_delay_milliseconds(200);

    fd = lwip_socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        bk_log_sink_printf(BK_LOG_ERR, "[udp] socket failed\r\n");
        rtos_delete_thread(NULL);
        return;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (lwip_bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        bk_log_sink_printf(BK_LOG_ERR, "[udp] bind:%u failed\r\n", (unsigned)port);
        lwip_close(fd);
        rtos_delete_thread(NULL);
        return;
    }
    bk_log_sink_printf(BK_LOG_INFO, "[udp] discovery listening on :%u\r\n", (unsigned)port);

    for (;;) {
        udp_ctx_t uc;
        int n;
        uc.fd = fd;
        uc.peer_len = sizeof(uc.peer);
        n = lwip_recvfrom(fd, buf, sizeof(buf), 0,
                          (struct sockaddr *)&uc.peer, &uc.peer_len);
        if (n > 0) {
            rpc_frame_view_t view;
            if (rpc_frame_decode(buf, (size_t)n, NULL, 0, 0, &view) == RPC_OK &&
                view.total_len == (size_t)n &&
                (view.cmd == RPC_CMD_PING || view.cmd == RPC_CMD_SYS_INFO)) {
                rpc_session_t sess;
                rpc_session_init(&sess, "udp", 1, udp_send_one, &uc);
                rtos_lock_mutex(&g_rpc_dispatch_mutex);
                rpc_dispatch_frame(&sess, buf, &view);
                rtos_unlock_mutex(&g_rpc_dispatch_mutex);
            }
        } else {
            rtos_delay_milliseconds(20);
        }
    }
}

void rpc_tcp_task(void *arg)
{
    static rpc_stream_rx_t s_rx;
    static uint8_t s_frame[RPC_MAX_FRAME_SIZE];
    static uint8_t s_rxbuf[512];
    int listen_fd;
    int opt = 1;
    struct sockaddr_in addr;
    uint16_t port = bk_config_get()->rpc_port;
    (void)arg;

    while (!bk_wifi_mgr_is_ready())
        rtos_delay_milliseconds(200);

    listen_fd = lwip_socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        bk_log_sink_printf(BK_LOG_ERR, "[tcp] socket failed\r\n");
        rtos_delete_thread(NULL);
        return;
    }
    lwip_setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (lwip_bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        lwip_listen(listen_fd, 2) < 0) {
        bk_log_sink_printf(BK_LOG_ERR, "[tcp] bind/listen:%u failed\r\n", (unsigned)port);
        lwip_close(listen_fd);
        rtos_delete_thread(NULL);
        return;
    }
    bk_log_sink_printf(BK_LOG_INFO, "[tcp] RPC v1 listening on :%u\r\n", (unsigned)port);

    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int cli = lwip_accept(listen_fd, (struct sockaddr *)&peer, &plen);
        if (cli < 0) {
            rtos_delay_milliseconds(50);
            continue;
        }
        {
            int nodelay = 1;
            struct timeval tv;
            rpc_session_t sess;
            tv.tv_sec = 5;
            tv.tv_usec = 0;
            lwip_setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            lwip_setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            rpc_stream_rx_init(&s_rx);
            rpc_session_init(&sess, "tcp", 1, tcp_send_all, &cli);
            bk_log_sink_printf(BK_LOG_INFO, "[tcp] client connected\r\n");

            for (;;) {
                int r = lwip_recv(cli, s_rxbuf, sizeof(s_rxbuf), 0);
                if (r > 0) {
                    size_t off = 0;
                    while (off < (size_t)r) {
                        size_t used = 0;
                        rpc_frame_view_t view;
                        if (rpc_stream_rx_feed(&s_rx, s_rxbuf + off, (size_t)r - off,
                                               &used, &view, s_frame, sizeof(s_frame)) == 1) {
                            rtos_lock_mutex(&g_rpc_dispatch_mutex);
                            rpc_dispatch_frame(&sess, s_frame, &view);
                            rtos_unlock_mutex(&g_rpc_dispatch_mutex);
                        }
                        if (used == 0u)
                            break;
                        off += used;
                    }
                } else if (r == 0) {
                    break; /* clean close */
                } else {
                    /* timeout allows checking reboot/keepalive */
                    if (rpc_dispatch_take_pending_reboot()) {
                        lwip_close(cli);
                        rtos_delay_milliseconds(300);
                        bk_reboot();
                    }
                    if (errno != EAGAIN && errno != EWOULDBLOCK)
                        break;
                }
            }
            lwip_close(cli);
            bk_log_sink_printf(BK_LOG_INFO, "[tcp] client closed\r\n");
        }
    }
}
