#ifndef BK_PROTOCOL_RPC_STREAM_RX_HPP
#define BK_PROTOCOL_RPC_STREAM_RX_HPP

#include <cstddef>
#include <cstdint>

#include "../core/rpc_codec.hpp"

namespace bk::protocol {

/* Stateful RPC v1 byte-stream framer with legacy resync semantics:
 * scans for "BK" magic, validates the fixed 16 B header, waits for the full
 * payload/auth_tag/CRC32, then decodes with core::decode_frame(). Malformed
 * or corrupt bytes are dropped one at a time until a valid frame is found.
 * Authentication tags are intentionally not verified here (the dispatcher's
 * AuthService verifies them so it can answer with AuthFail). */
class RpcStreamRx {
   public:
    constexpr RpcStreamRx() noexcept : buf_{}, len_(0u) {}

    void reset() noexcept { len_ = 0u; }
    size_t buffered() const noexcept { return len_; }

    /* Feed bytes into the internal fixed buffer. Returns true when one
     * complete valid frame is decoded into out_frame/out_view; out_frame_cap
     * must be >= core::kRpcMaxFrameBytes. *out_consumed receives the number
     * of input bytes copied into the internal buffer (legacy semantics):
     * bytes after the decoded frame remain buffered for the next call, which
     * may pass data=nullptr, data_len=0 to drain. */
    bool feed(const uint8_t* data, size_t data_len, core::FrameView& out_view,
              uint8_t* out_frame, size_t out_frame_cap,
              size_t* out_consumed = nullptr) noexcept;

    /* Legacy argument order convenience overload. */
    bool feed(const uint8_t* data, size_t data_len, size_t* out_consumed,
              core::FrameView& out_view, uint8_t* out_frame,
              size_t out_frame_cap) noexcept {
        return feed(data, data_len, out_view, out_frame, out_frame_cap,
                    out_consumed);
    }

   private:
    void drop_prefix(size_t n) noexcept;

    uint8_t buf_[core::kRpcMaxFrameBytes];
    size_t len_;
};

}  // namespace bk::protocol

#endif  // BK_PROTOCOL_RPC_STREAM_RX_HPP
