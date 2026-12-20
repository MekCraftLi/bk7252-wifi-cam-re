#include "rpc_stream_rx.h"
#include <string.h>

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static void drop_prefix(rpc_stream_rx_t *rx, size_t n)
{
    if (n >= rx->len) {
        rx->len = 0;
        return;
    }
    memmove(rx->buf, rx->buf + n, rx->len - n);
    rx->len -= n;
}

void rpc_stream_rx_init(rpc_stream_rx_t *rx)
{
    if (rx)
        rx->len = 0;
}

int rpc_stream_rx_feed(rpc_stream_rx_t *rx, const uint8_t *data, size_t data_len,
                       size_t *consumed, rpc_frame_view_t *out_view,
                       uint8_t *out_frame, size_t out_frame_cap)
{
    size_t used = 0;
    if (!rx || !out_view || !out_frame || out_frame_cap < RPC_MAX_FRAME_SIZE)
        return 0;

    for (;;) {
        /* 1. Try to parse what is already buffered. */
        while (rx->len >= 1u) {
            if (rx->buf[0] != RPC_MAGIC_0) {
                drop_prefix(rx, 1u);
                continue;
            }
            if (rx->len < 2u)
                break;
            if (rx->buf[1] != RPC_MAGIC_1) {
                drop_prefix(rx, 1u);
                continue;
            }
            if (rx->len < RPC_HEADER_SIZE)
                break;

            /* Header sanity checks before waiting for payload. */
            if (rx->buf[2] != RPC_VERSION_1 ||
                (rx->buf[3] & (uint8_t)~RPC_FLAGS_VALID_MASK) != 0u ||
                rd_le16(rx->buf + 14) != 0u) {
                drop_prefix(rx, 1u);
                continue;
            }
            {
                uint16_t plen = rd_le16(rx->buf + 12);
                size_t auth_len = (rx->buf[3] & RPC_FLAG_AUTH) ? RPC_AUTH_TAG_SIZE : 0u;
                size_t total = RPC_HEADER_SIZE + plen + auth_len + RPC_CRC32_SIZE;
                if (plen > RPC_MAX_PAYLOAD || total > RPC_MAX_FRAME_SIZE) {
                    drop_prefix(rx, 1u);
                    continue;
                }
                if (rx->len < total)
                    break;

                /* Validate frame CRC (defer HMAC check to dispatcher). */
                {
                    uint8_t saved_flags = rx->buf[3];
                    /* Temporarily decode without HMAC? Better: copy and check CRC directly. */
                    uint32_t expected_crc =
                        (uint32_t)rx->buf[total - 4u] |
                        ((uint32_t)rx->buf[total - 3u] << 8) |
                        ((uint32_t)rx->buf[total - 2u] << 16) |
                        ((uint32_t)rx->buf[total - 1u] << 24);
                    uint32_t actual_crc = rpc_crc32(rx->buf, total - 4u);
                    if (actual_crc != expected_crc) {
                        drop_prefix(rx, 1u);
                        continue;
                    }
                    memcpy(out_frame, rx->buf, total);
                    drop_prefix(rx, total);
                    memset(out_view, 0, sizeof(*out_view));
                    out_view->type = (uint8_t)(saved_flags & RPC_TYPE_MASK);
                    out_view->flags = saved_flags;
                    out_view->cmd = rd_le16(out_frame + 4);
                    out_view->status = rd_le16(out_frame + 6);
                    out_view->seq =
                        (uint32_t)out_frame[8] | ((uint32_t)out_frame[9] << 8) |
                        ((uint32_t)out_frame[10] << 16) | ((uint32_t)out_frame[11] << 24);
                    out_view->payload_len = plen;
                    out_view->reserved = 0u;
                    out_view->payload = out_frame + RPC_HEADER_SIZE;
                    out_view->auth_tag = auth_len ? (out_frame + RPC_HEADER_SIZE + plen) : NULL;
                    out_view->crc32 = expected_crc;
                    out_view->total_len = total;
                    if (consumed)
                        *consumed = used;
                    return 1;
                }
            }
        }

        /* 2. Refill from caller buffer. */
        if (!data || used >= data_len)
            break;
        {
            size_t room = sizeof(rx->buf) - rx->len;
            size_t take = data_len - used;
            if (take > room)
                take = room;
            if (take == 0u)
                break;
            memcpy(rx->buf + rx->len, data + used, take);
            rx->len += take;
            used += take;
        }
    }

    if (consumed)
        *consumed = used;
    return 0;
}
