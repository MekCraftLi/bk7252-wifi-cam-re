#include "http_push.hpp"

#include <cstdio>
#include <cstring>

#include "../utils/crc.hpp"

namespace bk::services {

namespace {

constexpr size_t kCameraJpegHeaderBytes = 628u;
constexpr uint32_t kCameraJpegHeaderCrc32 = 0x9C7118A7u;

const char* u64_to_dec(uint64_t val, char* buf, size_t cap) noexcept {
    if (!buf || cap < 2u) return "0";
    char tmp[24];
    size_t n = 0u;
    do {
        tmp[n++] = static_cast<char>('0' + (val % 10u));
        val /= 10u;
    } while (val > 0u && n < sizeof(tmp));
    size_t out_n = (n < (cap - 1u)) ? n : (cap - 1u);
    for (size_t i = 0u; i < out_n; ++i) {
        buf[i] = tmp[n - 1u - i];
    }
    buf[out_n] = '\0';
    return buf;
}

}  // namespace

size_t build_http_get_request(const char* host, uint16_t port, const char* path,
                              const char* bearer_token, char* out,
                              size_t out_cap) noexcept {
    if (!host || !path || !out || out_cap == 0u) return 0u;
    int n = 0;
    if (bearer_token != nullptr && bearer_token[0] != '\0') {
        n = std::snprintf(out, out_cap,
                          "GET %s HTTP/1.1\r\n"
                          "Host: %s:%u\r\n"
                          "Authorization: Bearer %s\r\n"
                          "Connection: keep-alive\r\n\r\n",
                          path, host, static_cast<unsigned>(port), bearer_token);
    } else {
        n = std::snprintf(out, out_cap,
                          "GET %s HTTP/1.1\r\n"
                          "Host: %s:%u\r\n"
                          "Connection: keep-alive\r\n\r\n",
                          path, host, static_cast<unsigned>(port));
    }
    if (n <= 0 || static_cast<size_t>(n) >= out_cap) return 0u;
    return static_cast<size_t>(n);
}

bool parse_server_time_ms(const char* http_response, size_t len,
                          uint64_t& out_server_ms) noexcept {
    out_server_ms = 0u;
    if (!http_response || len == 0u) return false;
    static constexpr char kKey[] = "\"server_time_ms\"";
    const size_t key_len = sizeof(kKey) - 1u;
    for (size_t i = 0u; i + key_len < len; ++i) {
        if (std::memcmp(http_response + i, kKey, key_len) != 0) continue;
        size_t pos = i + key_len;
        while (pos < len &&
               (http_response[pos] == ' ' || http_response[pos] == ':' ||
                http_response[pos] == '\t')) {
            ++pos;
        }
        uint64_t val = 0u;
        size_t digits = 0u;
        while (pos < len && http_response[pos] >= '0' &&
               http_response[pos] <= '9') {
            val = val * 10u + static_cast<uint64_t>(http_response[pos] - '0');
            ++pos;
            ++digits;
        }
        if (digits >= 12u && val >= 1500000000000ULL) {
            out_server_ms = val;
            return true;
        }
        return false;
    }
    return false;
}

size_t build_metrics_ingest_json(const char* device_id,
                                 const BatterySample* samples, size_t count,
                                 uint64_t server_now_ms, uint32_t device_now_ms,
                                 char* out, size_t out_cap) noexcept {
    if (!device_id || !samples || count == 0u || !out || out_cap == 0u) {
        return 0u;
    }
    size_t pos = 0u;
    int n = std::snprintf(out, out_cap,
                          "{\"device_id\":\"%s\",\"samples\":[", device_id);
    if (n <= 0 || static_cast<size_t>(n) >= out_cap) return 0u;
    pos = static_cast<size_t>(n);

    bool first = true;
    for (size_t i = 0u; i < count; ++i) {
        if (samples[i].valid == 0u) continue;
        const uint32_t age_ms = device_now_ms - samples[i].uptime_ms;
        const uint64_t ts_ms =
            (server_now_ms > age_ms) ? (server_now_ms - age_ms) : server_now_ms;
        char ts_str[24];
        u64_to_dec(ts_ms, ts_str, sizeof(ts_str));
        n = std::snprintf(
            out + pos, out_cap - pos,
            "%s{\"metric\":\"camera.battery_mv\",\"ts\":%s,\"value\":%u},"
            "{\"metric\":\"camera.charging\",\"ts\":%s,\"value\":%u}",
            first ? "" : ",", ts_str,
            static_cast<unsigned>(samples[i].mv),
            ts_str,
            samples[i].charging ? 1u : 0u);
        if (n <= 0 || static_cast<size_t>(n) >= (out_cap - pos)) {
            return 0u;
        }
        pos += static_cast<size_t>(n);
        first = false;
    }

    if (first) return 0u;
    if (pos + 3u > out_cap) return 0u;
    out[pos++] = ']';
    out[pos++] = '}';
    out[pos] = '\0';
    return pos;
}

size_t build_http_json_post_headers(const char* host, uint16_t port,
                                    const char* path, const char* bearer_token,
                                    size_t body_len, char* out,
                                    size_t out_cap) noexcept {
    if (!host || !path || !out || out_cap == 0u) return 0u;
    int n = 0;
    if (bearer_token != nullptr && bearer_token[0] != '\0') {
        n = std::snprintf(out, out_cap,
                          "POST %s HTTP/1.1\r\n"
                          "Host: %s:%u\r\n"
                          "Authorization: Bearer %s\r\n"
                          "Content-Type: application/json\r\n"
                          "Content-Length: %lu\r\n"
                          "Connection: keep-alive\r\n\r\n",
                          path, host, static_cast<unsigned>(port), bearer_token,
                          static_cast<unsigned long>(body_len));
    } else {
        n = std::snprintf(out, out_cap,
                          "POST %s HTTP/1.1\r\n"
                          "Host: %s:%u\r\n"
                          "Content-Type: application/json\r\n"
                          "Content-Length: %lu\r\n"
                          "Connection: keep-alive\r\n\r\n",
                          path, host, static_cast<unsigned>(port),
                          static_cast<unsigned long>(body_len));
    }
    if (n <= 0 || static_cast<size_t>(n) >= out_cap) return 0u;
    return static_cast<size_t>(n);
}

size_t build_camera_push_headers(const char* host, uint16_t port,
                                 const char* path, const char* bearer_token,
                                 size_t jpeg_len, const CameraPushMeta& meta,
                                 char* out, size_t out_cap) noexcept {
    if (!host || !path || !out || out_cap == 0u) return 0u;
    const char* dev = (meta.device_id && meta.device_id[0])
                          ? meta.device_id
                          : "cam-bk7252nl-01";
    const char* fw = meta.fw_version ? meta.fw_version : "";
    const char* ip = meta.ip_str ? meta.ip_str : "";
    int n = 0;
    if (bearer_token != nullptr && bearer_token[0] != '\0') {
        n = std::snprintf(
            out, out_cap,
            "POST %s HTTP/1.1\r\n"
            "Host: %s:%u\r\n"
            "Authorization: Bearer %s\r\n"
            "Content-Type: image/jpeg\r\n"
            "Content-Length: %lu\r\n"
            "X-Camera-Device: %s\r\n"
            "X-Camera-FW: %s\r\n"
            "X-Camera-IP: %s\r\n"
            "X-Camera-Battery-MV: %u\r\n"
            "X-Camera-Charging: %u\r\n"
            "X-Camera-Safe-Mode: %u\r\n"
            "X-Camera-RSSI: %d\r\n"
            "X-Camera-Free-Heap: %lu\r\n"
            "X-Camera-Capture-Ms: %lu\r\n"
            "Connection: keep-alive\r\n\r\n",
            path, host, static_cast<unsigned>(port), bearer_token,
            static_cast<unsigned long>(jpeg_len), dev, fw, ip,
            static_cast<unsigned>(meta.battery_mv), meta.charging ? 1u : 0u,
meta.safe_mode ? 1u : 0u,
            static_cast<int>(meta.rssi),
            static_cast<unsigned long>(meta.free_heap),
            static_cast<unsigned long>(meta.capture_ms));
    } else {
        n = std::snprintf(
            out, out_cap,
            "POST %s HTTP/1.1\r\n"
            "Host: %s:%u\r\n"
            "Content-Type: image/jpeg\r\n"
            "Content-Length: %lu\r\n"
            "X-Camera-Device: %s\r\n"
            "X-Camera-FW: %s\r\n"
            "X-Camera-IP: %s\r\n"
            "X-Camera-Battery-MV: %u\r\n"
            "X-Camera-Charging: %u\r\n"
            "X-Camera-Safe-Mode: %u\r\n"
            "X-Camera-RSSI: %d\r\n"
            "X-Camera-Free-Heap: %lu\r\n"
            "X-Camera-Capture-Ms: %lu\r\n"
            "Connection: keep-alive\r\n\r\n",
            path, host, static_cast<unsigned>(port),
            static_cast<unsigned long>(jpeg_len), dev, fw, ip,
            static_cast<unsigned>(meta.battery_mv), meta.charging ? 1u : 0u,
meta.safe_mode ? 1u : 0u,
            static_cast<int>(meta.rssi),
            static_cast<unsigned long>(meta.free_heap),
            static_cast<unsigned long>(meta.capture_ms));
    }
    if (n <= 0 || static_cast<size_t>(n) >= out_cap) return 0u;
    return static_cast<size_t>(n);
}

bool http_response_is_2xx(const char* http_response, size_t len) noexcept {
    if (!http_response || len < 12u) return false;
    if (std::memcmp(http_response, "HTTP/1.", 7u) != 0) return false;
    /* Find status code after first space. */
    size_t sp = 7u;
    while (sp < len && http_response[sp] != ' ') ++sp;
    if (sp + 3u >= len) return false;
    const char c0 = http_response[sp + 1u];
    const char c1 = http_response[sp + 2u];
    const char c2 = http_response[sp + 3u];
    return c0 == '2' && c1 >= '0' && c1 <= '9' && c2 >= '0' && c2 <= '9';
}

bool camera_jpeg_is_valid(const uint8_t* jpeg, size_t len) noexcept {
    if (jpeg == nullptr || len <= kCameraJpegHeaderBytes + 2u) return false;
    if (jpeg[0] != 0xFFu || jpeg[1] != 0xD8u) return false;
    if (jpeg[len - 2u] != 0xFFu || jpeg[len - 1u] != 0xD9u) return false;
    if (utils::crc32(jpeg, kCameraJpegHeaderBytes) !=
        kCameraJpegHeaderCrc32) {
        return false;
    }
    /* Canonical header (with SOS) ends at byte 628. Stream has no restart
     * markers, so 0xFF inside entropy must be stuffed as FF 00 (or be the
     * fill bytes right before the terminal FF D9). */
    size_t i = kCameraJpegHeaderBytes;
    while (i < len) {
        if (jpeg[i] != 0xFFu) {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < len && jpeg[j] == 0xFFu) ++j;
        if (j >= len) return false;
        if (jpeg[j] == 0x00u) {
            i = j + 1u;
            continue;
        }
        return jpeg[j] == 0xD9u && j == (len - 1u);
    }
    return false;
}

}  // namespace bk::services
