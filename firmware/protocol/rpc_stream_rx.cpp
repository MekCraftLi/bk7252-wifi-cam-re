#include "rpc_stream_rx.hpp"

#include <cstring>

#include "../utils/byte_order.hpp"

namespace bk::protocol {

void RpcStreamRx::drop_prefix(size_t n) noexcept {
    if (n >= len_) {
        len_ = 0u;
        return;
    }
    std::memmove(buf_, buf_ + n, len_ - n);
    len_ -= n;
}

bool RpcStreamRx::feed(const uint8_t* data, size_t data_len,
                       core::FrameView& out_view, uint8_t* out_frame,
                       size_t out_frame_cap, size_t* out_consumed) noexcept {
    size_t used = 0u;
    if (out_frame == nullptr || out_frame_cap < core::kRpcMaxFrameBytes) {
        if (out_consumed != nullptr) {
            *out_consumed = 0u;
        }
        return false;
    }

    for (;;) {
        /* 1. Try to decode a complete frame already buffered. */
        while (len_ > 0u) {
            if (buf_[0] != core::kRpcMagic0) {
                drop_prefix(1u);
                continue;
            }
            if (len_ < 2u) {
                break;
            }
            if (buf_[1] != core::kRpcMagic1) {
                drop_prefix(1u);
                continue;
            }
            if (len_ < core::kRpcHeaderBytes) {
                break;
            }
            if (buf_[2] != core::kRpcVersion ||
                (buf_[3] & static_cast<uint8_t>(~core::kRpcFlagsValidMask)) !=
                    0u ||
                utils::rd16_le(buf_ + 14) != 0u) {
                drop_prefix(1u);
                continue;
            }
            const uint16_t plen = utils::rd16_le(buf_ + 12);
            const size_t auth_len =
                (buf_[3] & core::kRpcFlagAuth) ? core::kRpcAuthTagBytes : 0u;
            const size_t total = core::kRpcHeaderBytes +
                                 static_cast<size_t>(plen) + auth_len +
                                 core::kRpcCrcBytes;
            if (plen > core::kRpcMaxPayload ||
                total > core::kRpcMaxFrameBytes) {
                drop_prefix(1u);
                continue;
            }
            if (len_ < total) {
                break;
            }

            std::memcpy(out_frame, buf_, total);
            core::FrameView view{};
            const core::RpcStatus rc = core::decode_frame(
                out_frame, total, nullptr, 0u, 0u, &view, false);
            if (rc != core::RpcStatus::Ok) {
                drop_prefix(1u);
                continue;
            }
            drop_prefix(total);
            out_view = view;
            if (out_consumed != nullptr) {
                *out_consumed = used;
            }
            return true;
        }

        /* 2. Refill from caller buffer. */
        if (data == nullptr || used >= data_len) {
            break;
        }
        const size_t room = sizeof(buf_) - len_;
        size_t take = data_len - used;
        if (take > room) {
            take = room;
        }
        if (take == 0u) {
            break;
        }
        std::memcpy(buf_ + len_, data + used, take);
        len_ += take;
        used += take;
    }

    if (out_consumed != nullptr) {
        *out_consumed = used;
    }
    return false;
}

}  // namespace bk::protocol
