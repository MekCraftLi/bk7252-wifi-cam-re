#include "bk_log_sink.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#ifndef BK_HOST_TEST
#include "include.h"
#include "arm_arch.h"
#include "sys_rtos.h"
#include "uart_pub.h"
extern void __real_bk_printf(const char *fmt, ...);
#define LOG_LOCK()   GLOBAL_INT_DECLARATION(); GLOBAL_INT_DISABLE()
#define LOG_UNLOCK() GLOBAL_INT_RESTORE()
#else
#define LOG_LOCK()   do {} while (0)
#define LOG_UNLOCK() do {} while (0)
#endif

static uint8_t  s_ring[BK_LOG_RING_SIZE];
static uint32_t s_head = 0;      /* next write position [0..SIZE-1] */
static uint32_t s_used = 0;      /* valid bytes [0..SIZE] */
static uint32_t s_dropped = 0;
static uint8_t  s_level = BK_LOG_INFO;
static volatile int s_uart_mirror = 1;

void bk_log_sink_init(uint8_t level, int uart_mirror)
{
    LOG_LOCK();
    s_head = 0;
    s_used = 0;
    s_dropped = 0;
    s_level = (level <= BK_LOG_DEBUG) ? level : BK_LOG_INFO;
    s_uart_mirror = uart_mirror ? 1 : 0;
    LOG_UNLOCK();
}

void bk_log_sink_set_level(uint8_t level)
{
    if (level <= BK_LOG_DEBUG)
        s_level = level;
}

uint8_t bk_log_sink_get_level(void)
{
    return s_level;
}

void bk_log_sink_set_uart_mirror(int enabled)
{
    s_uart_mirror = enabled ? 1 : 0;
}

int bk_log_sink_get_uart_mirror(void)
{
    return s_uart_mirror;
}

void bk_log_sink_reset(void)
{
    LOG_LOCK();
    s_head = 0;
    s_used = 0;
    s_dropped = 0;
    LOG_UNLOCK();
}

uint32_t bk_log_sink_dropped(void)
{
    return s_dropped;
}

void bk_log_sink_write(uint8_t level, const char *data, size_t len)
{
    size_t first;
    if (!data || len == 0u)
        return;

    LOG_LOCK();
    if (s_level == BK_LOG_OFF || level > s_level) {
        s_dropped++;
        LOG_UNLOCK();
        return;
    }
    if (len >= BK_LOG_RING_SIZE) {
        data += (len - BK_LOG_RING_SIZE);
        len = BK_LOG_RING_SIZE;
    }
    first = BK_LOG_RING_SIZE - s_head;
    if (len <= first) {
        memcpy(s_ring + s_head, data, len);
    } else {
        memcpy(s_ring + s_head, data, first);
        memcpy(s_ring, data + first, len - first);
    }
    s_head = (uint32_t)((s_head + len) % BK_LOG_RING_SIZE);
    s_used = (uint32_t)((s_used + len > BK_LOG_RING_SIZE) ? BK_LOG_RING_SIZE : (s_used + len));
    LOG_UNLOCK();
}

size_t bk_log_sink_read(uint32_t offset, uint8_t *out, size_t max_len, uint32_t *out_total)
{
    uint32_t total, avail, start, first;
    size_t copy_len;

    if (!out || max_len == 0u)
        return 0u;

    LOG_LOCK();
    total = s_used;
    if (out_total)
        *out_total = total;
    if (offset >= total) {
        LOG_UNLOCK();
        return 0u;
    }
    avail = total - offset;
    copy_len = (avail < max_len) ? avail : max_len;
    start = (s_head + BK_LOG_RING_SIZE - total + offset) % BK_LOG_RING_SIZE;
    first = BK_LOG_RING_SIZE - start;
    if (copy_len <= first) {
        memcpy(out, s_ring + start, copy_len);
    } else {
        memcpy(out, s_ring + start, first);
        memcpy(out + first, s_ring, copy_len - first);
    }
    LOG_UNLOCK();
    return copy_len;
}

void bk_log_sink_printf(uint8_t level, const char *fmt, ...)
{
    char buf[160];
    int n;
    va_list ap;

    if (!fmt)
        return;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof(buf))
        n = (int)(sizeof(buf) - 1);
    bk_log_sink_write(level, buf, (size_t)n);
#ifndef BK_HOST_TEST
    if (s_uart_mirror)
        bk_send_string(UART1_PORT, buf);
#endif
}

#ifndef BK_HOST_TEST
/* Intercept all SDK bk_printf/os_printf calls via -Wl,-wrap,bk_printf so
 * UART1 binary RPC mode is never corrupted by stray driver prints. */
void __wrap_bk_printf(const char *fmt, ...)
{
    char buf[160];
    int n;
    va_list ap;

    if (!fmt)
        return;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof(buf))
        n = (int)(sizeof(buf) - 1);
    bk_log_sink_write(BK_LOG_INFO, buf, (size_t)n);
    if (s_uart_mirror)
        bk_send_string(UART1_PORT, buf);
}
#endif
