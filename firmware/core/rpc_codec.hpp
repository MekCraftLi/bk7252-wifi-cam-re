#ifndef BK_CORE_RPC_CODEC_HPP
#define BK_CORE_RPC_CODEC_HPP

#include <cstddef>
#include <cstdint>

#include "../config/app_config.hpp"
#include "status.hpp"

namespace bk::core {

/* Canonical RPC v1 wire framing: 16 B LE header ("BK", ver=1) + payload
 * (<= 1024 B) + optional 16 B HMAC-SHA256 auth_tag + 4 B IEEE CRC-32.
 * Wire-compatible with field_base/tools/rpc_client.py. */
inline constexpr uint8_t kRpcMagic0 = 0x42u; /* 'B' */
inline constexpr uint8_t kRpcMagic1 = 0x4Bu; /* 'K' */
inline constexpr uint8_t kRpcVersion = 0x01u;

inline constexpr size_t kRpcHeaderBytes = config::kRpcHeaderSize;   /* 16 */
inline constexpr size_t kRpcAuthTagBytes = config::kRpcAuthTagSize; /* 16 */
inline constexpr size_t kRpcCrcBytes = config::kRpcCrc32Size;       /* 4 */
inline constexpr size_t kRpcMaxPayload = config::kMaxPayloadSize;   /* 1024 */
inline constexpr size_t kRpcMaxFrameBytes = config::kMaxFrameSize;  /* 1060 */
inline constexpr size_t kRpcChunkHeaderBytes = 16u;
inline constexpr size_t kRpcMaxChunkBytes = config::kMaxChunkData;  /* 1008 */

inline constexpr uint8_t kRpcTypeMask = 0x03u;
inline constexpr uint8_t kRpcTypeReq = 0x00u;
inline constexpr uint8_t kRpcTypeResp = 0x01u;
inline constexpr uint8_t kRpcTypeEvent = 0x02u;
inline constexpr uint8_t kRpcTypeChunk = 0x03u;
inline constexpr uint8_t kRpcFlagAuth = 0x04u;
inline constexpr uint8_t kRpcFlagDangerousAck = 0x08u;
inline constexpr uint8_t kRpcFlagsValidMask = 0x0Fu;

inline constexpr uint8_t kRpcChunkFlagSof = 0x01u;
inline constexpr uint8_t kRpcChunkFlagEof = 0x02u;
inline constexpr uint8_t kRpcChunkFlagRetransmit = 0x04u;
inline constexpr uint8_t kRpcChunkFlagsValidMask = 0x07u;

/* Decoded view of a complete frame; pointers alias the input buffer. */
struct FrameView {
    uint8_t type;
    uint8_t flags;
    uint16_t cmd;
    uint16_t status;
    uint32_t seq;
    uint16_t payload_len;
    uint16_t reserved;
    const uint8_t* payload;
    const uint8_t* auth_tag;
    uint32_t crc32;
    size_t total_len;
};

/* Decoded view of a DATA_CHUNK payload (frame payload, payload_len >= 16). */
struct ChunkView {
    uint32_t stream_id;
    uint32_t total_len;
    uint32_t offset;
    uint16_t chunk_len;
    uint8_t chunk_flags;
    uint8_t reserved;
    const uint8_t* data;
};

/* auth_tag = HMAC-SHA256(key, nonce_le32 || header_payload)[0..15]. */
RpcStatus compute_auth_tag(const uint8_t* key, size_t key_len, uint32_t nonce,
                           const uint8_t* header_payload,
                           size_t header_payload_len,
                           uint8_t out[kRpcAuthTagBytes]) noexcept;

RpcStatus encode_frame(uint8_t flags, uint16_t cmd, uint16_t status,
                       uint32_t seq, const uint8_t* payload,
                       uint16_t payload_len, const uint8_t* key,
                       size_t key_len, uint32_t nonce, uint8_t* out,
                       size_t out_cap, size_t* out_len) noexcept;

RpcStatus decode_frame(const uint8_t* frame, size_t frame_len,
                       const uint8_t* key, size_t key_len, uint32_t nonce,
                       FrameView* view, bool verify_auth = true) noexcept;

RpcStatus encode_chunk_payload(uint32_t stream_id, uint32_t total_len,
                               uint32_t offset, uint8_t chunk_flags,
                               const uint8_t* data, uint16_t data_len,
                               uint8_t* out, size_t out_cap,
                               uint16_t* out_len) noexcept;

RpcStatus decode_chunk_payload(const uint8_t* payload, uint16_t payload_len,
                               ChunkView* view) noexcept;

}  // namespace bk::core

#endif  // BK_CORE_RPC_CODEC_HPP
