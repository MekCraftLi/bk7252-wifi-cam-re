#ifndef BK_LOG_SINK_H
#define BK_LOG_SINK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BK_LOG_RING_SIZE   8192u

enum {
    BK_LOG_OFF   = 0,
    BK_LOG_ERR   = 1,
    BK_LOG_WARN  = 2,
    BK_LOG_INFO  = 3,
    BK_LOG_DEBUG = 4
};

void     bk_log_sink_init(uint8_t level, int uart_mirror);
void     bk_log_sink_set_level(uint8_t level);
uint8_t  bk_log_sink_get_level(void);
void     bk_log_sink_set_uart_mirror(int enabled);
int      bk_log_sink_get_uart_mirror(void);

void     bk_log_sink_write(uint8_t level, const char *data, size_t len);
void     bk_log_sink_printf(uint8_t level, const char *fmt, ...);

/* Read ring snapshot: returns bytes copied starting at logical offset from
 * oldest retained byte; writes total retained bytes into *out_total. */
size_t   bk_log_sink_read(uint32_t offset, uint8_t *out, size_t max_len, uint32_t *out_total);
uint32_t bk_log_sink_dropped(void);
void     bk_log_sink_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* BK_LOG_SINK_H */
