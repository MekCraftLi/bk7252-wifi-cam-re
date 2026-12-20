#ifndef RPC_DISPATCH_H
#define RPC_DISPATCH_H

#include <stddef.h>
#include <stdint.h>
#include "rpc_v1.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*rpc_send_fn)(void *ctx, const uint8_t *frame, size_t len);

typedef struct {
    const char  *transport_name;   /* "uart1", "tcp", "udp" */
    int          is_network;       /* 1 if TCP/UDP (strict auth policy) */
    uint32_t     session_nonce;    /* per-connection challenge nonce */
    uint32_t     last_auth_seq;    /* anti-replay for authenticated frames */
    uint8_t      authed;           /* 1 after AUTH_LOGIN success */
    uint8_t      crash_reported;   /* 1 after EVT_CRASH_DETECTED sent */
    rpc_send_fn  send;
    void        *send_ctx;
} rpc_session_t;

void rpc_session_init(rpc_session_t *sess, const char *name, int is_network,
                      rpc_send_fn send, void *send_ctx);

/* Process one CRC-verified frame decoded by rpc_stream_rx or UDP recv.
 * Sends RESP / CHUNK / EVENT frames via sess->send. */
void rpc_dispatch_frame(rpc_session_t *sess, const uint8_t *raw_frame,
                        const rpc_frame_view_t *view);

/* Optional hook for reboot scheduling (e.g., delay 500ms after sending RESP). */
int  rpc_dispatch_take_pending_reboot(void);

#ifdef __cplusplus
}
#endif

#endif /* RPC_DISPATCH_H */
