#ifndef RPC_STREAM_RX_H
#define RPC_STREAM_RX_H

#include <stddef.h>
#include <stdint.h>
#include "rpc_v1.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t buf[RPC_MAX_FRAME_SIZE];
    size_t  len;
} rpc_stream_rx_t;

void rpc_stream_rx_init(rpc_stream_rx_t *rx);

/* Feed 1..N bytes into sliding window; returns:
 *   1 if a complete valid RPC v1 frame was decoded into *out_view (and consumed
 *     from rx buffer — caller must copy/process before next feed call!),
 *   0 if more bytes are needed,
 *  <0 shouldn't happen (corrupt bytes are automatically dropped & resynced).
 * Note: authentication verification is performed in rpc_dispatch so the
 * framer stays transport-agnostic. */
int rpc_stream_rx_feed(rpc_stream_rx_t *rx, const uint8_t *data, size_t data_len,
                       size_t *consumed, rpc_frame_view_t *out_view,
                       uint8_t *out_frame, size_t out_frame_cap);

#ifdef __cplusplus
}
#endif

#endif /* RPC_STREAM_RX_H */
