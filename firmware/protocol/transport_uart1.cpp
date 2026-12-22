#include <cstdint>
#include <cstring>

#include "config/app_config.hpp"
#include "protocol/rpc_dispatcher.hpp"
#include "protocol/rpc_stream_rx.hpp"

extern "C" {
#include "include.h"
#include "drv_model_pub.h"
#include "rtos_pub.h"
#include "uart_pub.h"
extern int uart_write_byte(int uport, char c);
extern void bk_reboot(void);
}

extern bk::protocol::RpcDispatcher g_dispatcher;
extern beken_mutex_t g_rpc_mutex;
extern void bkr1_set_uart_rpc_active(bool active);

namespace {

bool uart1_send_all(void*, const uint8_t* frame, size_t len) {
    if (!frame || len == 0u) return false;
    for (size_t i = 0; i < len; ++i) {
        uart_write_byte(UART1_PORT, static_cast<char>(frame[i]));
    }
    return true;
}

}  // namespace

extern "C" void rpc_uart1_task(void*) {
    static bk::protocol::RpcStreamRx s_rx;
    static uint8_t s_frame[bk::core::kRpcMaxFrameBytes];
    static uint8_t s_rxbuf[128];
    static bk::protocol::RpcSession s_sess;

    UINT32 status = 0;
    DD_HANDLE uart_hdl = ddev_open(const_cast<char*>(UART1_DEV_NAME), &status, 0);

    s_rx.reset();
    g_dispatcher.init_session(s_sess, "uart1", false, uart1_send_all, nullptr);

    uint32_t last_rx_ms = 0;
    bool quiet = false;

    for (;;) {
        size_t n = 0;
        if (uart_hdl != DD_HANDLE_UNVALID) {
            UINT32 got = ddev_read(uart_hdl, reinterpret_cast<char*>(s_rxbuf),
                                   sizeof(s_rxbuf), 0);
            if (got != static_cast<UINT32>(-1) && got > 0u) {
                n = static_cast<size_t>(got);
            }
        }
        if (n > 0u) {
            size_t off = 0;
            while (off < n) {
                size_t used = 0;
                bk::core::FrameView view{};
                if (s_rx.feed(s_rxbuf + off, n - off, &used, view, s_frame,
                              sizeof(s_frame))) {
                    last_rx_ms = rtos_get_time();
                    if (!quiet) {
                        quiet = true;
                        bkr1_set_uart_rpc_active(true);
                    }
                    rtos_lock_mutex(&g_rpc_mutex);
                    g_dispatcher.dispatch_frame(s_sess, s_frame, view);
                    rtos_unlock_mutex(&g_rpc_mutex);
                }
                if (used == 0u) break;
                off += used;
            }
        } else {
            if (quiet && (rtos_get_time() - last_rx_ms > 5000u)) {
                quiet = false;
                bkr1_set_uart_rpc_active(false);
            }
            if (g_dispatcher.take_pending_reboot()) {
                rtos_delay_milliseconds(250);
                bk_reboot();
            }
            rtos_delay_milliseconds(quiet ? 5 : 50);
        }
    }
}
