#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "config/app_config.hpp"
#include "config/board_config.hpp"
#include "config/storage_layout.hpp"
#include "drivers/camera_capture.hpp"
#include "drivers/fault_hook.hpp"
#include "drivers/flash_driver.hpp"
#include "drivers/gc0312_driver.hpp"
#include "drivers/gpio_driver.hpp"
#include "drivers/i2c1_driver.hpp"
#include "drivers/power_driver.hpp"
#include "drivers/saradc_driver.hpp"
#include "drivers/sdio_storage.hpp"
#include "drivers/wifi_driver.hpp"
#include "protocol/rpc_dispatcher.hpp"
#include "services/auth_service.hpp"
#include "services/battery_buffer.hpp"
#include "services/boot_guard.hpp"
#include "services/camera_service.hpp"
#include "services/config_service.hpp"
#include "services/http_push.hpp"
#include "services/log_service.hpp"
#include "services/monitor_service.hpp"
#include "services/ota_service.hpp"
#include "services/sleep_policy.hpp"
#include "services/watchdog_service.hpp"
#include "utils/battery.hpp"
#include "utils/byte_order.hpp"

#ifdef BK_HAS_LOCAL_WIFI_CFG
#include "base/local_wifi_cfg.h"
#endif

#ifndef BK_PUSH_HOST
#define BK_PUSH_HOST bk::config::kDefaultPushHost
#endif
#ifndef BK_PUSH_PORT
#define BK_PUSH_PORT bk::config::kDefaultPushPort
#endif
#ifndef BK_PUSH_TOKEN
#define BK_PUSH_TOKEN ""
#endif

extern "C" {
#include "include.h"
#include "rtos_pub.h"
#include "uart_pub.h"
#include "start_type_pub.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#ifdef bind
#undef bind
#endif
extern void bk_reboot(void);
extern int __real_bk_printf(const char* fmt, ...);
extern void rpc_uart1_task(void* arg);
extern void rpc_tcp_task(void* arg);
extern void rpc_udp_task(void* arg);
extern void cam_udp_stream_task(void* arg);
extern bool bkr1_cam_stream_start(uint16_t interval_ms, uint16_t ttl_sec,
                                  uint32_t& out_session_id, uint16_t& out_port);
extern void bkr1_cam_stream_stop();
extern bool bkr1_cam_stream_active();
extern void transport_update_sysinfo_snapshot(const uint8_t data[76]);
}

/* --- Global concrete instances (constexpr default ctors -> ZERO .init_array!) --- */
bk::drivers::FlashDriver g_flash;
bk::drivers::FaultHook g_fault_hook;
bk::drivers::GpioDriver g_gpio;
bk::drivers::SaradcDriver g_adc;
bk::drivers::I2c1Driver g_i2c1;
bk::drivers::Gc0312Driver g_gc0312;
bk::drivers::CameraCaptureDriver g_camera_drv;
bk::drivers::SdioStorageDriver g_sd;
bk::drivers::WifiDriver g_wifi;
bk::drivers::PowerDriver g_power;

bk::services::ConfigService g_config;
bk::services::BootGuardService g_boot_guard;
bk::services::LogService g_log;
bk::services::OtaService g_ota;
bk::services::AuthService g_auth;
bk::services::MonitorService g_monitor;
bk::services::CameraService g_camera_svc;
bk::services::WatchdogService g_watchdog;

bk::protocol::RpcDispatcher g_dispatcher;
beken_mutex_t g_rpc_mutex = nullptr;

namespace {

volatile bool s_uart_rpc_active = false;
volatile bool s_push_window_active = false;
volatile bool s_sleep_in_progress = false;
volatile uint32_t s_rpc_hold_until_ms = 0u;
volatile uint32_t s_mode_wake_hold_until_ms = 0u;
uint32_t s_boot_ms = 0u;

char s_printf_buf[256];
char s_http_req[1536];
/* Fits one merged upload of all 32 buffered battery samples (~4.5 KiB JSON). */
char s_http_json[6144];
char s_http_rx[1536];
bk::services::BatteryHistoryBuffer s_batt_buf;
bk::services::BatterySample s_batch_samples[
    bk::services::BatteryHistoryBuffer::kCapacity];

class RtosTimeSource final : public bk::core::ITimeSource {
   public:
    constexpr RtosTimeSource() noexcept = default;
    uint32_t now_ms() override { return rtos_get_time(); }
};

class NullEventSink final : public bk::core::IEventSink {
   public:
    constexpr NullEventSink() noexcept = default;
    void emit(bk::core::RpcCmd, const uint8_t*, size_t) override {}
};

RtosTimeSource s_time;
NullEventSink s_event_sink;

void hook_sys_info(void*, bk::protocol::SysInfoExtra& out) {
    bk::drivers::WifiStatus ws{};
    g_wifi.get_status(ws);
    out.wifi_mode = ws.mode;
    out.connected = ws.connected;
    out.rssi = ws.rssi;
    std::memcpy(out.ip, ws.ip, sizeof(out.ip));
    std::memcpy(out.mac, ws.mac, sizeof(out.mac));
    out.free_heap = static_cast<uint32_t>(xPortGetFreeHeapSize());
}

bool hook_crash_get(void*, bk::core::CrashRecord& out) {
    return g_fault_hook.get_record(out);
}

bool hook_crash_clear(void*) {
    return g_fault_hook.clear_record() == bk::core::RpcStatus::Ok;
}

bool hook_mem_peek(void*, uint32_t addr, uint32_t& value) {
    if ((addr & 3u) != 0u) return false;
    value = *reinterpret_cast<volatile uint32_t*>(addr);
    return true;
}

bool hook_mem_poke(void*, uint32_t addr, uint32_t value) {
    if ((addr & 3u) != 0u) return false;
    if (addr < 0x00800000u || addr >= 0x00C00000u) return false;
    *reinterpret_cast<volatile uint32_t*>(addr) = value;
    return true;
}

bool hook_mem_dump(void*, uint32_t addr, uint8_t* out, uint32_t len) {
    if (!out || len == 0u || len > 4096u) return false;
    if ((addr + len <= 0x00200000u && addr + len >= addr) ||
        (addr >= 0x00400000u && addr + len <= 0x00480000u)) {
        std::memcpy(out, reinterpret_cast<const void*>(addr), len);
        return true;
    }
    return false;
}

void hook_reboot(void*) { bk_reboot(); }

bool hook_factory_reset(void*) {
    g_config.init(&g_flash);
    g_config.load();
    return g_config.save() == bk::core::RpcStatus::Ok;
}

void hook_set_power_save(void*, bool enable) {
    if (g_boot_guard.is_safe_mode()) {
        g_wifi.set_power_save(false);
        return;
    }
    g_wifi.set_power_save(enable);
}

bool hook_cam_stream_start(void*, uint16_t interval_ms, uint16_t ttl_sec,
                           uint32_t& out_session_id, uint16_t& out_port) {
    return bkr1_cam_stream_start(interval_ms, ttl_sec, out_session_id,
                                 out_port);
}

void hook_cam_stream_stop(void*) { bkr1_cam_stream_stop(); }

bk::core::RpcStatus ota_pending_cb(void* ctx, const char* version) {
    auto* bg = static_cast<bk::services::BootGuardService*>(ctx);
    return bg ? bg->set_ota_pending(version) : bk::core::RpcStatus::BadArg;
}

void publish_sysinfo_snapshot() {
    uint8_t out[76]{};
    const char* ver = bk::config::kFirmwareVersion;
    size_t vn = std::strlen(ver);
    if (vn > 23u) vn = 23u;
    std::memcpy(out, ver, vn);
    bk::utils::wr32_le(out + 24, rtos_get_time());
    const auto& bs = g_boot_guard.state();
    bk::utils::wr32_le(out + 28, bs.last_reset_reason);
    bk::utils::wr16_le(out + 32, bs.fail_cnt);
    out[34] = g_boot_guard.is_safe_mode() ? 1u : 0u;
    out[35] = static_cast<uint8_t>(bs.ota_state);
    bk::utils::wr32_le(out + 36, bs.safe_mode_flags);
    bk::drivers::WifiStatus ws{};
    g_wifi.get_status(ws);
    out[40] = ws.mode;
    out[41] = ws.connected;
    out[42] = static_cast<uint8_t>(ws.rssi);
    out[43] = g_config.config().auth_required ? 1u : 0u;
    std::memcpy(out + 44, ws.ip, 4u);
    std::memcpy(out + 48, ws.mac, 6u);
    bk::utils::wr16_le(out + 54, g_config.config().rpc_port);
    bk::utils::wr32_le(out + 56, static_cast<uint32_t>(xPortGetFreeHeapSize()));
    bk::utils::wr32_le(out + 60, bk::config::kOtaDlSize);
    transport_update_sysinfo_snapshot(out);
}

bool hook_safe_mode_set(void*, uint8_t action) {
    if (action == 1u) {
        g_boot_guard.enter_safe_mode(bk::core::kSafeFlagManual);
        if (!g_wifi.is_started()) {
            g_wifi.start(g_config.config());
        }
    } else if (action == 0u) {
        g_boot_guard.exit_safe_mode();
    }
    publish_sysinfo_snapshot();
    return true;
}

const char* active_device_id() {
    const char* id = g_config.config().device_id;
    return (id[0] != '\0' && std::strcmp(id, "bkr1-001") != 0)
               ? id
               : bk::config::kDefaultDeviceId;
}

bool send_all_tcp(int sock, const uint8_t* buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        const size_t rem = len - off;
        const size_t chunk = (rem > 1460u) ? 1460u : rem;
        const int n = lwip_send(sock, reinterpret_cast<const char*>(buf + off),
                                chunk, 0);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

int connect_push_server() {
    const int sock = lwip_socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    struct timeval tv{};
    tv.tv_sec = static_cast<long>(bk::config::kPushHttpTimeoutMs / 1000u);
    tv.tv_usec = static_cast<long>((bk::config::kPushHttpTimeoutMs % 1000u) * 1000u);
    lwip_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    lwip_setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(BK_PUSH_PORT));
    addr.sin_addr.s_addr = inet_addr(BK_PUSH_HOST);
    if (lwip_connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        lwip_close(sock);
        return -1;
    }
    return sock;
}

char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool ci_starts_with(const char* p, const char* lit, size_t lit_len) {
    for (size_t i = 0u; i < lit_len; ++i) {
        if (ascii_lower(p[i]) != ascii_lower(lit[i])) return false;
    }
    return true;
}

bool ci_contains(const char* hay, size_t hay_len, const char* needle,
                 size_t needle_len) {
    if (needle_len == 0u || hay_len < needle_len) return false;
    for (size_t i = 0u; i + needle_len <= hay_len; ++i) {
        if (ci_starts_with(hay + i, needle, needle_len)) return true;
    }
    return false;
}

bool parse_content_length_header(const char* buf, size_t header_len,
                                 size_t& out_len) {
    static constexpr char kName[] = "content-length:";
    const size_t name_len = sizeof(kName) - 1u;
    size_t line_start = 0u;
    while (line_start < header_len) {
        size_t line_end = line_start;
        while (line_end < header_len && buf[line_end] != '\n') ++line_end;
        if (line_end >= line_start + name_len &&
            ci_starts_with(buf + line_start, kName, name_len)) {
            size_t pos = line_start + name_len;
            while (pos < line_end && (buf[pos] == ' ' || buf[pos] == '\t')) {
                ++pos;
            }
            size_t value = 0u;
            bool digits = false;
            while (pos < line_end && buf[pos] >= '0' && buf[pos] <= '9') {
                value = value * 10u + static_cast<size_t>(buf[pos] - '0');
                ++pos;
                digits = true;
            }
            if (digits) {
                out_len = value;
                return true;
            }
        }
        line_start = line_end + 1u;
    }
    return false;
}

bool chunked_response_complete(const char* buf, size_t total,
                               size_t header_len) {
    if (total <= header_len) return false;
    const char* body = buf + header_len;
    const size_t body_len = total - header_len;
    if (body_len >= 5u && std::memcmp(body, "0\r\n\r\n", 5u) == 0) {
        return true;
    }
    static constexpr char kEnd[] = "\r\n0\r\n\r\n";
    const size_t end_len = sizeof(kEnd) - 1u;
    if (body_len < end_len) return false;
    for (size_t i = 0u; i + end_len <= body_len; ++i) {
        if (std::memcmp(body + i, kEnd, end_len) == 0) return true;
    }
    return false;
}

/* HTTP/1.1 keep-alive-aware response reader: parses Content-Length (or
 * chunked terminator) so multiple push requests can share one TCP socket. */
size_t read_http_response(int sock, char* buf, size_t cap) {
    if (sock < 0 || !buf || cap <= 1u) return 0u;
    size_t total = 0u;
    size_t header_len = 0u;
    size_t content_len = 0u;
    bool have_headers = false;
    bool has_cl = false;
    bool chunked = false;
    bool read_to_close = false;
    while (total + 1u < cap) {
        const int n = lwip_recv(sock, buf + total, cap - 1u - total, 0);
        if (n <= 0) {
            buf[total] = '\0';
            return read_to_close ? total : 0u;
        }
        total += static_cast<size_t>(n);
        buf[total] = '\0';
        if (!have_headers) {
            char* end = std::strstr(buf, "\r\n\r\n");
            if (end == nullptr) continue;
            have_headers = true;
            header_len = static_cast<size_t>(end - buf) + 4u;
            has_cl = parse_content_length_header(buf, header_len, content_len);
            chunked = ci_contains(buf, header_len, "chunked", 7u);
            if (!has_cl && !chunked) read_to_close = true;
        }
        if (has_cl) {
            size_t need = header_len + content_len;
            if (need >= cap) need = cap - 1u;
            if (total >= need) {
                buf[total] = '\0';
                return total;
            }
        } else if (chunked) {
            if (chunked_response_complete(buf, total, header_len)) {
                buf[total] = '\0';
                return total;
            }
        }
    }
    buf[total] = '\0';
    return total;
}

bool http_exchange(int& sock, const char* req, size_t req_len,
                   const uint8_t* body, size_t body_len, char* rx,
                   size_t rx_cap, size_t& rx_len) {
    rx_len = 0u;
    if (sock < 0) sock = connect_push_server();
    if (sock < 0) return false;
    bool sent = send_all_tcp(sock, reinterpret_cast<const uint8_t*>(req),
                             req_len);
    if (sent && body != nullptr && body_len > 0u) {
        sent = send_all_tcp(sock, body, body_len);
    }
    if (!sent) {
        lwip_close(sock);
        sock = -1;
        return false;
    }
    rx_len = read_http_response(sock, rx, rx_cap);
    if (rx_len == 0u) {
        lwip_close(sock);
        sock = -1;
        return false;
    }
    return bk::services::http_response_is_2xx(rx, rx_len);
}

bool fetch_server_time_ms(int& sock, uint64_t& out_server_ms) {
    out_server_ms = 0u;
    const size_t req_len = bk::services::build_http_get_request(
        BK_PUSH_HOST, static_cast<uint16_t>(BK_PUSH_PORT),
        bk::config::kDefaultServerStatusPath, BK_PUSH_TOKEN, s_http_req,
        sizeof(s_http_req));
    if (req_len == 0u) return false;

    size_t rx_len = 0u;
    if (!http_exchange(sock, s_http_req, req_len, nullptr, 0u, s_http_rx,
                       sizeof(s_http_rx), rx_len)) {
        return false;
    }
    return bk::services::parse_server_time_ms(s_http_rx, rx_len,
                                               out_server_ms);
}

size_t push_buffered_metrics(int& sock, uint64_t server_now_ms,
                             uint32_t device_now_ms) {
    if (server_now_ms == 0u || s_batt_buf.empty()) return 0u;
    const size_t take = s_batt_buf.count();
    for (size_t i = 0u; i < take; ++i) {
        if (!s_batt_buf.at(i, s_batch_samples[i])) {
            return 0u;
        }
    }
    const size_t body_len = bk::services::build_metrics_ingest_json(
        active_device_id(), s_batch_samples, take, server_now_ms,
        device_now_ms, s_http_json, sizeof(s_http_json));
    if (body_len == 0u) return 0u;

    const size_t hdr_len = bk::services::build_http_json_post_headers(
        BK_PUSH_HOST, static_cast<uint16_t>(BK_PUSH_PORT),
        bk::config::kDefaultPushMetricsPath, BK_PUSH_TOKEN, body_len,
        s_http_req, sizeof(s_http_req));
    if (hdr_len == 0u) return 0u;

    size_t rx_len = 0u;
    if (!http_exchange(
            sock, s_http_req, hdr_len,
            reinterpret_cast<const uint8_t*>(s_http_json), body_len, s_http_rx,
            sizeof(s_http_rx), rx_len)) {
        return 0u;
    }
    s_batt_buf.pop_front(take);
    return 1u;
}

bool http_push_jpeg(int& sock, const uint8_t* jpeg, uint32_t jpeg_len,
                    uint16_t batt_mv, bool charging, uint32_t capture_ms,
                    const bk::drivers::WifiStatus& ws) {
    if (!jpeg || jpeg_len == 0u) return false;

    bk::services::CameraPushMeta meta{};
    meta.device_id = active_device_id();
    meta.fw_version = bk::config::kFirmwareVersion;
    meta.ip_str = ws.ip;
    meta.battery_mv = batt_mv;
    meta.charging = charging;
    meta.safe_mode = g_boot_guard.is_safe_mode();
    meta.rssi = ws.rssi;
    meta.free_heap = static_cast<uint32_t>(xPortGetFreeHeapSize());
    meta.capture_ms = capture_ms;

    const size_t hdr_len = bk::services::build_camera_push_headers(
        BK_PUSH_HOST, static_cast<uint16_t>(BK_PUSH_PORT),
        bk::config::kDefaultPushImagePath, BK_PUSH_TOKEN, jpeg_len, meta,
        s_http_req, sizeof(s_http_req));
    if (hdr_len == 0u) return false;

    size_t rx_len = 0u;
    return http_exchange(sock, s_http_req, hdr_len, jpeg, jpeg_len, s_http_rx,
                         sizeof(s_http_rx), rx_len);
}

void record_battery_sample_now(uint32_t now_ms) {
    g_monitor.poll();
    if (g_monitor.battery_mv() > 0u) {
        s_batt_buf.push(now_ms, g_monitor.battery_mv(), g_monitor.charging());
    }
}

void run_periodic_push_cycle() {
    if (g_boot_guard.is_safe_mode()) return;

    s_push_window_active = true;
    g_power.resume_temp_detect();
    g_log.printf(bk::core::LogLevel::Info,
                 "[push] wakeup: samples=%u, starting Wi-Fi\r\n",
                 static_cast<unsigned>(s_batt_buf.count()));

    if (!g_wifi.is_started()) {
        g_wifi.start(g_config.config());
    }

    const uint32_t wait_start = rtos_get_time();
    while (!g_wifi.is_ready() && !g_boot_guard.is_safe_mode()) {
        g_wifi.poll(g_config.config(), false);
        if (rtos_get_time() - wait_start >= bk::config::kPushWifiWaitMs) {
            break;
        }
        rtos_delay_milliseconds(250);
    }

    if (g_boot_guard.is_safe_mode()) {
        s_push_window_active = false;
        return;
    }

    if (g_wifi.is_ready()) {
        int push_sock = -1;
        bk::drivers::WifiStatus ws{};
        g_wifi.get_status(ws);
        publish_sysinfo_snapshot();

        uint64_t server_now_ms = 0u;
        const bool time_ok = fetch_server_time_ms(push_sock, server_now_ms);
        const uint32_t dev_now_ms = rtos_get_time();
        size_t batches = 0u;
        if (time_ok && !s_batt_buf.empty()) {
            batches =
                push_buffered_metrics(push_sock, server_now_ms, dev_now_ms);
        }

        const uint16_t batt_mv = g_monitor.battery_mv();
        const bool charging = g_monitor.charging();
        /* Close keep-alive socket before capture so lwIP/Wi-Fi traffic does not
         * contend with JPEG RX DMA while frames are being encoded. */
        if (push_sock >= 0) {
            lwip_close(push_sock);
            push_sock = -1;
        }
        const uint8_t* data = nullptr;
        uint32_t len = 0u;
        bk::core::CaptureMeta meta{};
        const uint32_t t0 = rtos_get_time();

        if (g_rpc_mutex != nullptr) rtos_lock_mutex(&g_rpc_mutex);
        auto rc = g_camera_svc.capture(data, len, &meta);
        const uint32_t cap_ms = rtos_get_time() - t0;
        const bool img_ok =
            (rc == bk::core::RpcStatus::Ok && data != nullptr && len > 0u)
                ? http_push_jpeg(push_sock, data, len, batt_mv, charging,
                                 cap_ms, ws)
                : false;
        /* Cut camera rail power immediately between 10-min captures. */
        g_camera_drv.power_off();
        if (g_rpc_mutex != nullptr) rtos_unlock_mutex(&g_rpc_mutex);

        if (push_sock >= 0) {
            lwip_close(push_sock);
            push_sock = -1;
        }

        g_log.printf(
            bk::core::LogLevel::Info,
            "[push] rc=%u len=%lu mv=%u chg=%u batches=%u img=%u rem=%u\r\n",
            static_cast<unsigned>(rc), static_cast<unsigned long>(len),
            static_cast<unsigned>(batt_mv), charging ? 1u : 0u,
            static_cast<unsigned>(batches), img_ok ? 1u : 0u,
            static_cast<unsigned>(s_batt_buf.count()));
    } else {
        g_log.printf(bk::core::LogLevel::Warn,
                     "[push] Wi-Fi timeout; keeping %u samples buffered\r\n",
                     static_cast<unsigned>(s_batt_buf.count()));
    }

    publish_sysinfo_snapshot();
    s_push_window_active = false;
}

bool abort_sleep_cb(void*) {
    if (g_boot_guard.is_safe_mode()) return true;
    if (g_ota.status().state == bk::core::OtaState::Receiving) return true;
    if (bkr1_cam_stream_active()) return true;
    if (!g_gpio.read_pin(bk::config::kPinKeySafeMode)) return true;
    return false;
}

void post_sleep_tick_cb(uint32_t, void*) {
    g_watchdog.kick_monitor(rtos_get_time());
}

void supervisor_task(void*) {
    static constexpr uint32_t kConfirmAfterMs = 15000u;
    s_boot_ms = rtos_get_time();
    uint32_t next_sample_ms = s_boot_ms + bk::config::kBatterySampleIntervalMs;
    uint32_t next_push_ms = s_boot_ms + bk::config::kBootOnlineGraceMs;
    bool confirmed = false;

    for (;;) {
        const uint32_t now_ms = rtos_get_time();
        const bool safe = g_boot_guard.is_safe_mode();
        const auto& cfg = g_config.config();

        if (safe) {
            if (!g_wifi.is_started()) {
                g_wifi.start(cfg);
            }
            g_wifi.poll(cfg, true);
        } else if (g_wifi.is_started()) {
            g_wifi.poll(cfg, cfg.sta_ssid[0] == '\0');
        }
        publish_sysinfo_snapshot();

        if (!confirmed && (now_ms - s_boot_ms >= kConfirmAfterMs)) {
            g_boot_guard.confirm_healthy();
            confirmed = true;
            g_log.printf(bk::core::LogLevel::Info, "[boot] health confirmed\r\n");
        }

        if (static_cast<int32_t>(now_ms - next_sample_ms) >= 0) {
            record_battery_sample_now(now_ms);
            next_sample_ms = now_ms + bk::config::kBatterySampleIntervalMs;
        }

        if (!safe && static_cast<int32_t>(now_ms - next_push_ms) >= 0) {
            record_battery_sample_now(rtos_get_time());
            next_sample_ms = rtos_get_time() + bk::config::kBatterySampleIntervalMs;
            run_periodic_push_cycle();
            next_push_ms = rtos_get_time() + bk::config::kPushIntervalMs;
        }

        const uint32_t cur_ms = rtos_get_time();
        bk::services::SleepInputs sin{};
        sin.safe_mode = g_boot_guard.is_safe_mode();
        sin.ota_receiving =
            (g_ota.status().state == bk::core::OtaState::Receiving);
        sin.stream_active = bkr1_cam_stream_active();
        sin.mode_key_held = !g_gpio.read_pin(bk::config::kPinKeySafeMode);
        sin.sleep_enabled = true;
        sin.now_ms = cur_ms;
        sin.boot_ms = s_boot_ms;
        sin.boot_grace_ms = bk::config::kBootOnlineGraceMs;
        sin.rpc_hold_until_ms = s_rpc_hold_until_ms;
        sin.mode_wake_hold_until_ms = s_mode_wake_hold_until_ms;
        sin.next_sample_ms = next_sample_ms;
        sin.next_push_ms = next_push_ms;

        const uint32_t sleep_ms = bk::services::SleepPolicy::next_sleep_ms(
            sin, bk::config::kBatterySampleIntervalMs);
        if (sleep_ms >= 500u) {
            s_sleep_in_progress = true;
            g_gpio.write_pin(bk::config::kPinLedBlue, false);
            g_gpio.write_pin(bk::config::kPinIrLed, false);
            g_camera_drv.power_off();
            g_sd.suspend_for_sleep();
            if (g_wifi.is_started()) {
                g_wifi.stop();
            }
            const auto wake = g_power.lowvol_sleep_ms(
                sleep_ms, bk::config::kPinKeySafeMode, abort_sleep_cb, nullptr,
                post_sleep_tick_cb, nullptr);
            s_sleep_in_progress = false;

            if (wake == bk::drivers::WakeReason::Gpio ||
                wake == bk::drivers::WakeReason::Aborted) {
                s_mode_wake_hold_until_ms =
                    rtos_get_time() + bk::config::kModeWakeHoldMs;
            }
        } else {
            rtos_delay_milliseconds(250);
        }
    }
}

void monitor_task(void*) {
    bk::services::ModeHoldDetector hold_detector(
        bk::config::kSafeKeyLongPressMs);
    uint32_t last_mon_poll_ms = 0u;

    for (;;) {
        const uint32_t now_ms = rtos_get_time();
        if (!s_sleep_in_progress &&
            (last_mon_poll_ms == 0u ||
             static_cast<uint32_t>(now_ms - last_mon_poll_ms) >= 5000u)) {
            g_monitor.poll();
            last_mon_poll_ms = now_ms;
        }
        g_watchdog.kick_monitor(now_ms);

        /* Long-press MODE (GPIO12) >= 3s toggles Safe Mode (continuous OTA). */
        const bool mode_pressed = !g_gpio.read_pin(bk::config::kPinKeySafeMode);
        if (hold_detector.update(mode_pressed, now_ms)) {
            if (!g_boot_guard.is_safe_mode()) {
                g_boot_guard.enter_safe_mode(bk::core::kSafeFlagManual);
                g_log.printf(
                    bk::core::LogLevel::Warn,
                    "[mode] long-press 3s -> SAFE MODE ON (OTA ready)\r\n");
                if (!g_wifi.is_started()) {
                    g_wifi.start(g_config.config());
                }
            } else {
                g_boot_guard.exit_safe_mode();
                g_log.printf(
                    bk::core::LogLevel::Info,
                    "[mode] long-press 3s -> SAFE MODE OFF (low-power)\r\n");
            }
            publish_sysinfo_snapshot();
        }

        rtos_delay_milliseconds(bk::config::kMonitorPollMs);
    }
}

void wdt_guard_task(void*) {
    for (;;) {
        rtos_delay_milliseconds(1000);
        auto reason = g_watchdog.check(rtos_get_time());
        if (reason != bk::services::HangReason::None) {
            g_log.printf(bk::core::LogLevel::Error,
                         "[wdt] hang reason=%u, rebooting\r\n",
                         static_cast<unsigned>(reason));
            rtos_delay_milliseconds(50);
            bk_reboot();
        }
    }
}

void led_blink_task(void*) {
    rtos_delay_milliseconds(200);
    for (;;) {
        if (g_boot_guard.is_safe_mode()) {
            g_gpio.write_pin(bk::config::kPinLedBlue, true);
            rtos_delay_milliseconds(bk::utils::kSafeModeLedOnMs);
            g_gpio.write_pin(bk::config::kPinLedBlue, false);
            rtos_delay_milliseconds(bk::utils::kSafeModeLedOffMs);
        } else if (s_push_window_active || g_wifi.is_ready()) {
            g_gpio.write_pin(bk::config::kPinLedBlue, true);
            rtos_delay_milliseconds(bk::utils::kBatteryLedOnMs);
            g_gpio.write_pin(bk::config::kPinLedBlue, false);
            const uint32_t off_ms =
                bk::utils::battery_led_off_ms(g_monitor.battery_percent());
            rtos_delay_milliseconds(off_ms);
        } else {
            g_gpio.write_pin(bk::config::kPinLedBlue, false);
            rtos_delay_milliseconds(250);
        }
    }
}

}  // namespace

void bkr1_set_uart_rpc_active(bool active) {
    s_uart_rpc_active = active;
    g_log.set_uart_mirror(!active);
}

void bkr1_note_rpc_activity(uint16_t cmd) {
    (void)cmd;
    const uint32_t now = rtos_get_time();
    s_rpc_hold_until_ms = now + bk::config::kRpcActivityHoldMs;
}

/* Disable BLE to save SRAM/Flash for Wi-Fi + Camera + SDIO. */
extern "C" void __wrap_ble_entry(void) {}
extern "C" int cli_init(void) { return 0; }

static bool is_sdk_spam(const char* buf, size_t len) {
    if (len == 1u && buf[0] == 'i') return true;
    if (len == 2u && buf[0] == 'i' && (buf[1] == '\n' || buf[1] == '\r')) return true;
    if (len == 3u && buf[0] == 'i' && buf[1] == '\r' && buf[2] == '\n') return true;
    return false;
}

/* Mirror SDK bk_printf into LogService ring buffer; silence UART1 during RPC. */
extern "C" int __wrap_bk_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(s_printf_buf, sizeof(s_printf_buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t len = (static_cast<size_t>(n) < sizeof(s_printf_buf))
                         ? static_cast<size_t>(n)
                         : (sizeof(s_printf_buf) - 1u);
        if (!is_sdk_spam(s_printf_buf, len)) {
            g_log.log_raw(bk::core::LogLevel::Info,
                          reinterpret_cast<const uint8_t*>(s_printf_buf), len);
        }
        if (!s_uart_rpc_active) {
            return __real_bk_printf("%s", s_printf_buf);
        }
        return n;
    }
    return 0;
}

extern "C" void user_main(void) {
    g_log.init(bk::core::LogLevel::Info, true);
    g_gpio.init();
    g_adc.init();
    g_fault_hook.init(g_flash);

    g_config.init(&g_flash);
    (void)g_config.load();
    bool cfg_loaded = g_config.loaded_from_flash();
#ifdef BK_HAS_LOCAL_WIFI_CFG
    if (g_config.config().sta_ssid[0] == '\0') {
        (void)g_config.set_param(
            bk::core::ConfigKey::StaSsid,
            reinterpret_cast<const uint8_t*>(BK_DEFAULT_STA_SSID),
            std::strlen(BK_DEFAULT_STA_SSID));
        (void)g_config.set_param(
            bk::core::ConfigKey::StaPsk,
            reinterpret_cast<const uint8_t*>(BK_DEFAULT_STA_PSK),
            std::strlen(BK_DEFAULT_STA_PSK));
    }
#endif

    bool safe_key = !g_gpio.read_pin(bk::config::kPinKeySafeMode);
    bool has_crash = g_fault_hook.has_record();
    uint32_t rst_reason = static_cast<uint32_t>(bk_misc_get_start_type());
    g_boot_guard.init(&g_flash);
    (void)g_boot_guard.early_init(safe_key, rst_reason, has_crash);
    g_ota.init(&g_flash, ota_pending_cb, &g_boot_guard);
    g_auth.init(g_config.config().auth_key, g_config.config().auth_key_len,
                &s_time);

    g_i2c1.init();
    g_gc0312.init(g_i2c1);
    g_camera_drv.bind(g_i2c1, g_gc0312);
    g_camera_svc.init(&g_camera_drv, &g_sd, &s_time);

    auto sd_st = g_sd.mount();
    g_log.printf(
        bk::core::LogLevel::Info,
        "[bkr1] C++17 Field Base %s | cfg=%s | safe=%u | fail=%u | sd=%s | rst=0x%08lx\r\n",
        BK_FW_VERSION,
        cfg_loaded ? "flash" : "defaults",
        static_cast<unsigned>(g_boot_guard.is_safe_mode()),
        static_cast<unsigned>(g_boot_guard.state().fail_cnt),
        (sd_st == bk::core::RpcStatus::Ok) ? "mounted" : "none",
        static_cast<unsigned long>(rst_reason));

    g_monitor.init(&g_gpio, &g_adc, &g_sd, &s_event_sink,
                   g_config.config().battery_low_mv,
                   bk::config::kDefaultBatteryHysteresisMv);

    bk::protocol::DispatcherDeps deps{};
    deps.config = &g_config;
    deps.boot_guard = &g_boot_guard;
    deps.log = &g_log;
    deps.ota = &g_ota;
    deps.auth = &g_auth;
    deps.camera = &g_camera_svc;
    deps.gpio = &g_gpio;
    deps.adc = &g_adc;
    deps.i2c = &g_i2c1;
    deps.storage = &g_sd;
    deps.time = &s_time;
    deps.system.sys_info = hook_sys_info;
    deps.system.crash_get = hook_crash_get;
    deps.system.crash_clear = hook_crash_clear;
    deps.system.mem_peek = hook_mem_peek;
    deps.system.mem_poke = hook_mem_poke;
    deps.system.mem_dump = hook_mem_dump;
    deps.system.reboot = hook_reboot;
    deps.system.factory_reset = hook_factory_reset;
    deps.system.set_power_save = hook_set_power_save;
    deps.system.cam_stream_start = hook_cam_stream_start;
    deps.system.cam_stream_stop = hook_cam_stream_stop;
    deps.system.safe_mode_set = hook_safe_mode_set;
    g_dispatcher.init(deps);

    rtos_init_mutex(&g_rpc_mutex);
    g_watchdog.init(rtos_get_time());
    g_wifi.set_power_save(false);
    g_wifi.start(g_config.config());
    publish_sysinfo_snapshot();

    rtos_create_thread(nullptr, BEKEN_APPLICATION_PRIORITY, "bkr1_sup",
                       supervisor_task, bk::config::kStackSupervisor, 0);
    rtos_create_thread(nullptr, BEKEN_APPLICATION_PRIORITY, "bkr1_mon",
                       monitor_task, bk::config::kStackMonitor, 0);
    rtos_create_thread(nullptr, BEKEN_APPLICATION_PRIORITY, "rpc_uart",
                       rpc_uart1_task, bk::config::kStackRpcUart, 0);
    rtos_create_thread(nullptr, BEKEN_APPLICATION_PRIORITY, "rpc_tcp",
                       rpc_tcp_task, bk::config::kStackRpcTcp, 0);
    rtos_create_thread(nullptr, BEKEN_APPLICATION_PRIORITY, "rpc_udp",
                       rpc_udp_task, bk::config::kStackRpcUdp, 0);
    rtos_create_thread(nullptr, BEKEN_APPLICATION_PRIORITY, "cam_udp",
                       cam_udp_stream_task, bk::config::kStackRpcUdp, 0);
    rtos_create_thread(nullptr, BEKEN_APPLICATION_PRIORITY + 1, "bkr1_wdt",
                       wdt_guard_task, 1024, 0);
    rtos_create_thread(nullptr, BEKEN_APPLICATION_PRIORITY, "bkr1_led",
                       led_blink_task, 1024, 0);
}
