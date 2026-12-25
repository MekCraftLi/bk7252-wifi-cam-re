#ifndef BK_SERVICES_HTTP_PUSH_HPP
#define BK_SERVICES_HTTP_PUSH_HPP

#include <cstddef>
#include <cstdint>

#include "battery_buffer.hpp"

namespace bk::services {

struct CameraPushMeta {
    const char* device_id;
    const char* fw_version;
    const char* ip_str;
    uint16_t battery_mv;
    bool charging;
    bool safe_mode;
    int8_t rssi;
    uint32_t free_heap;
    uint32_t capture_ms;
};

/**
 * Pure HTTP/1.1 + JSON formatting helpers for keeper-server push endpoints.
 * Zero heap allocation; safe for both host unit tests and BK7252N target.
 */
size_t build_http_get_request(const char* host, uint16_t port, const char* path,
                              const char* bearer_token, char* out,
                              size_t out_cap) noexcept;

bool parse_server_time_ms(const char* http_response, size_t len,
                          uint64_t& out_server_ms) noexcept;

size_t build_metrics_ingest_json(const char* device_id,
                                 const BatterySample* samples, size_t count,
                                 uint64_t server_now_ms, uint32_t device_now_ms,
                                 char* out, size_t out_cap) noexcept;

size_t build_http_json_post_headers(const char* host, uint16_t port,
                                    const char* path, const char* bearer_token,
                                    size_t body_len, char* out,
                                    size_t out_cap) noexcept;

size_t build_camera_push_headers(const char* host, uint16_t port,
                                 const char* path, const char* bearer_token,
                                 size_t jpeg_len, const CameraPushMeta& meta,
                                 char* out, size_t out_cap) noexcept;

bool http_response_is_2xx(const char* http_response, size_t len) noexcept;

/**
 * Validates a trimmed GC0312 EJPEG frame without decoding it:
 * canonical 628-byte header CRC32, stuffed entropy scan, terminal EOI.
 */
bool camera_jpeg_is_valid(const uint8_t* jpeg, size_t len) noexcept;

}  // namespace bk::services

#endif  // BK_SERVICES_HTTP_PUSH_HPP
