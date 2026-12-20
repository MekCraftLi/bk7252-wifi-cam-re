#include "rpc_codec.hpp"

#include <cstring>

#include "../utils/byte_order.hpp"
#include "../utils/crc.hpp"

namespace bk::core {
namespace {

bool ct_equal(const uint8_t* a, const uint8_t* b, size_t len) noexcept {
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; ++i) {
        diff = static_cast<uint8_t>(diff | (a[i] ^ b[i]));
    }
    return diff == 0u;
}

}  // namespace

RpcStatus compute_auth_tag(const uint8_t* key, size_t key_len, uint32_t nonce,
                           const uint8_t* header_payload,
                           size_t header_payload_len,
                           uint8_t out[kRpcAuthTagBytes]) noexcept {
    if (key == nullptr || key_len == 0u || out == nullptr) {
        return RpcStatus::BadArg;
    }
    if (header_payload_len != 0u && header_payload == nullptr) {
        return RpcStatus::BadArg;
    }
    uint8_t nonce_le[4];
    utils::wr32_le(nonce_le, nonce);
    uint8_t digest[32];
    utils::hmac_sha256_parts(key, key_len, nonce_le, sizeof(nonce_le),
                             header_payload, header_payload_len, digest);
    std::memcpy(out, digest, kRpcAuthTagBytes);
    return RpcStatus::Ok;
}

RpcStatus encode_frame(uint8_t flags, uint16_t cmd, uint16_t status,
                       uint32_t seq, const uint8_t* payload,
                       uint16_t payload_len, const uint8_t* key,
                       size_t key_len, uint32_t nonce, uint8_t* out,
                       size_t out_cap, size_t* out_len) noexcept {
    if (out == nullptr || out_len == nullptr) {
        return RpcStatus::BadArg;
    }
    if ((flags & static_cast<uint8_t>(~kRpcFlagsValidMask)) != 0u) {
        return RpcStatus::BadArg;
    }
    const uint8_t type = static_cast<uint8_t>(flags & kRpcTypeMask);
    if (type != kRpcTypeResp && status != to_u16(RpcStatus::Ok)) {
        return RpcStatus::BadArg;
    }
    if (payload_len > kRpcMaxPayload ||
        (payload_len != 0u && payload == nullptr)) {
        return RpcStatus::BadLen;
    }

    const bool auth = (flags & kRpcFlagAuth) != 0u;
    const size_t covered_len = kRpcHeaderBytes +
                               static_cast<size_t>(payload_len) +
                               (auth ? kRpcAuthTagBytes : 0u);
    const size_t total_len = covered_len + kRpcCrcBytes;
    if (out_cap < total_len) {
        return RpcStatus::BadLen;
    }
    if (auth && (key == nullptr || key_len == 0u)) {
        return RpcStatus::AuthRequired;
    }

    out[0] = kRpcMagic0;
    out[1] = kRpcMagic1;
    out[2] = kRpcVersion;
    out[3] = flags;
    utils::wr16_le(out + 4, cmd);
    utils::wr16_le(out + 6, status);
    utils::wr32_le(out + 8, seq);
    utils::wr16_le(out + 12, payload_len);
    utils::wr16_le(out + 14, 0u);
    if (payload_len != 0u) {
        std::memcpy(out + kRpcHeaderBytes, payload, payload_len);
    }

    if (auth) {
        const RpcStatus rc =
            compute_auth_tag(key, key_len, nonce, out,
                             kRpcHeaderBytes + payload_len,
                             out + kRpcHeaderBytes + payload_len);
        if (rc != RpcStatus::Ok) {
            return rc;
        }
    }
    utils::wr32_le(out + covered_len,
                   utils::crc32(out, covered_len));
    *out_len = total_len;
    return RpcStatus::Ok;
}

RpcStatus decode_frame(const uint8_t* frame, size_t frame_len,
                       const uint8_t* key, size_t key_len, uint32_t nonce,
                       FrameView* view, bool verify_auth) noexcept {
    if (frame == nullptr || view == nullptr) {
        return RpcStatus::BadArg;
    }
    if (frame_len < kRpcHeaderBytes) {
        return RpcStatus::BadLen;
    }
    if (frame[0] != kRpcMagic0 || frame[1] != kRpcMagic1 ||
        frame[2] != kRpcVersion) {
        return RpcStatus::BadVer;
    }
    const uint8_t flags = frame[3];
    if ((flags & static_cast<uint8_t>(~kRpcFlagsValidMask)) != 0u) {
        return RpcStatus::BadArg;
    }
    const uint8_t type = static_cast<uint8_t>(flags & kRpcTypeMask);
    const uint16_t payload_len = utils::rd16_le(frame + 12);
    const uint16_t reserved = utils::rd16_le(frame + 14);
    const uint16_t status = utils::rd16_le(frame + 6);
    if (reserved != 0u) {
        return RpcStatus::BadArg;
    }
    if (type != kRpcTypeResp && status != to_u16(RpcStatus::Ok)) {
        return RpcStatus::BadArg;
    }
    if (payload_len > kRpcMaxPayload) {
        return RpcStatus::BadLen;
    }

    const size_t auth_len = (flags & kRpcFlagAuth) ? kRpcAuthTagBytes : 0u;
    const size_t covered_len =
        kRpcHeaderBytes + static_cast<size_t>(payload_len) + auth_len;
    const size_t total_len = covered_len + kRpcCrcBytes;
    if (frame_len < total_len) {
        return RpcStatus::BadLen;
    }
    const uint32_t expected_crc = utils::rd32_le(frame + covered_len);
    const uint32_t actual_crc = utils::crc32(frame, covered_len);
    if (actual_crc != expected_crc) {
        return RpcStatus::BadCrc;
    }

    if (auth_len != 0u && verify_auth) {
        uint8_t expected_tag[kRpcAuthTagBytes];
        if (key == nullptr || key_len == 0u) {
            return RpcStatus::AuthRequired;
        }
        const RpcStatus rc = compute_auth_tag(
            key, key_len, nonce, frame, kRpcHeaderBytes + payload_len,
            expected_tag);
        if (rc != RpcStatus::Ok) {
            return rc;
        }
        if (!ct_equal(expected_tag, frame + kRpcHeaderBytes + payload_len,
                      kRpcAuthTagBytes)) {
            return RpcStatus::AuthFail;
        }
    }

    std::memset(view, 0, sizeof(*view));
    view->type = type;
    view->flags = flags;
    view->cmd = utils::rd16_le(frame + 4);
    view->status = status;
    view->seq = utils::rd32_le(frame + 8);
    view->payload_len = payload_len;
    view->reserved = reserved;
    view->payload = frame + kRpcHeaderBytes;
    view->auth_tag =
        auth_len != 0u ? (frame + kRpcHeaderBytes + payload_len) : nullptr;
    view->crc32 = expected_crc;
    view->total_len = total_len;
    return RpcStatus::Ok;
}

RpcStatus encode_chunk_payload(uint32_t stream_id, uint32_t total_len,
                               uint32_t offset, uint8_t chunk_flags,
                               const uint8_t* data, uint16_t data_len,
                               uint8_t* out, size_t out_cap,
                               uint16_t* out_len) noexcept {
    if (out == nullptr || out_len == nullptr) {
        return RpcStatus::BadArg;
    }
    if ((chunk_flags & static_cast<uint8_t>(~kRpcChunkFlagsValidMask)) != 0u) {
        return RpcStatus::BadArg;
    }
    if (data_len != 0u && data == nullptr) {
        return RpcStatus::BadArg;
    }
    if (data_len > kRpcMaxChunkBytes) {
        return RpcStatus::BadLen;
    }
    const size_t total_out = kRpcChunkHeaderBytes + data_len;
    if (out_cap < total_out) {
        return RpcStatus::BadLen;
    }

    utils::wr32_le(out + 0, stream_id);
    utils::wr32_le(out + 4, total_len);
    utils::wr32_le(out + 8, offset);
    utils::wr16_le(out + 12, data_len);
    out[14] = chunk_flags;
    out[15] = 0u;
    if (data_len != 0u) {
        std::memcpy(out + kRpcChunkHeaderBytes, data, data_len);
    }
    *out_len = static_cast<uint16_t>(total_out);
    return RpcStatus::Ok;
}

RpcStatus decode_chunk_payload(const uint8_t* payload, uint16_t payload_len,
                               ChunkView* view) noexcept {
    if (payload == nullptr || view == nullptr) {
        return RpcStatus::BadArg;
    }
    if (payload_len < kRpcChunkHeaderBytes) {
        return RpcStatus::BadLen;
    }
    const uint16_t chunk_len = utils::rd16_le(payload + 12);
    if (chunk_len !=
        static_cast<uint16_t>(payload_len - kRpcChunkHeaderBytes)) {
        return RpcStatus::BadLen;
    }
    if ((payload[14] &
         static_cast<uint8_t>(~kRpcChunkFlagsValidMask)) != 0u) {
        return RpcStatus::BadArg;
    }
    if (payload[15] != 0u) {
        return RpcStatus::BadArg;
    }

    std::memset(view, 0, sizeof(*view));
    view->stream_id = utils::rd32_le(payload + 0);
    view->total_len = utils::rd32_le(payload + 4);
    view->offset = utils::rd32_le(payload + 8);
    view->chunk_len = chunk_len;
    view->chunk_flags = payload[14];
    view->reserved = payload[15];
    view->data = payload + kRpcChunkHeaderBytes;
    return RpcStatus::Ok;
}

}  // namespace bk::core
