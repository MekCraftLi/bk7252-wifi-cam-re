#include "rpc_dispatch.h"
#include "rpc_stream_rx.h"
#include "bk_log_sink.h"
#include "include.h"
#include "rtos_pub.h"
#include "uart_pub.h"
#include "drv_model_pub.h"

extern beken_mutex_t g_rpc_dispatch_mutex;
extern int uart_write_byte(int uport, char c);

static int uart1_send(void *ctx, const uint8_t *frame, size_t len)
{
    size_t i;
    (void)ctx;
    for (i = 0; i < len; i++)
        uart_write_byte(UART1_PORT, (char)frame[i]);
    return 0;
}

void rpc_uart1_task(void *arg)
{
    static rpc_stream_rx_t s_rx;
    static uint8_t s_frame[RPC_MAX_FRAME_SIZE];
    static uint8_t s_chunk[128];
    UINT32 status = 0;
    DD_HANDLE uart_hdl;
    rpc_session_t sess;
    rpc_frame_view_t view;
    (void)arg;

    rpc_stream_rx_init(&s_rx);
    rpc_session_init(&sess, "uart1", 0, uart1_send, NULL);
    uart_hdl = ddev_open(UART1_DEV_NAME, &status, 0);

    for (;;) {
        size_t n = 0;
        if (uart_hdl != DD_HANDLE_UNVALID) {
            UINT32 got = ddev_read(uart_hdl, (char *)s_chunk, sizeof(s_chunk), 0);
            if (got != (UINT32)-1 && got > 0u)
                n = (size_t)got;
        }
        if (n > 0u) {
            size_t off = 0;
            while (off < n) {
                size_t used = 0;
                if (rpc_stream_rx_feed(&s_rx, s_chunk + off, n - off, &used,
                                       &view, s_frame, sizeof(s_frame)) == 1) {
                    /* Auto-silence UART1 text logs as soon as a valid RPC frame arrives. */
                    if (bk_log_sink_get_uart_mirror())
                        bk_log_sink_set_uart_mirror(0);
                    rtos_lock_mutex(&g_rpc_dispatch_mutex);
                    rpc_dispatch_frame(&sess, s_frame, &view);
                    rtos_unlock_mutex(&g_rpc_dispatch_mutex);
                }
                if (used == 0u)
                    break;
                off += used;
            }
        } else {
            rtos_delay_milliseconds(5);
        }
    }
}
