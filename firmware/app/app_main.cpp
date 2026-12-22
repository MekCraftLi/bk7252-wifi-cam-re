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
#include "drivers/saradc_driver.hpp"
#include "drivers/sdio_storage.hpp"
#include "drivers/wifi_driver.hpp"
#include "protocol/rpc_dispatcher.hpp"
#include "services/auth_service.hpp"
#include "services/boot_guard.hpp"
#include "services/camera_service.hpp"
#include "services/config_service.hpp"
#include "services/log_service.hpp"
#include "services/monitor_service.hpp"
#include "services/ota_service.hpp"
#include "services/watchdog_service.hpp"
#include "utils/battery.hpp"
#include "utils/byte_order.hpp"

#ifdef BK_HAS_LOCAL_WIFI_CFG
#include "base/local_wifi_cfg.h"
#endif

extern "C" {
#include "include.h"
#include "rtos_pub.h"
#include "uart_pub.h"
#include "start_type_pub.h"

extern uint32_t xPortGetFreeHeapSize(void);
extern void bk_reboot(void);
extern int __real_bk_printf(const char* fmt, ...);
extern void rpc_uart1_task(void* arg);
extern void rpc_tcp_task(void* arg);
extern void rpc_udp_task(void* arg);
extern void cam_udp_stream_task(void* arg);
extern bool bkr1_cam_stream_start(uint16_t interval_ms, uint16_t ttl_sec,
                                  uint32_t& out_session_id, uint16_t& out_port);
extern void bkr1_cam_stream_stop();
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
char s_printf_buf[256];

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

void supervisor_task(void*) {
    static constexpr uint32_t kConfirmAfterMs = 15000u;
    uint32_t start_ms = rtos_get_time();
    bool confirmed = false;

    for (;;) {
        g_wifi.poll(g_config.config());
        publish_sysinfo_snapshot();
        if (!confirmed && (rtos_get_time() - start_ms >= kConfirmAfterMs)) {
            g_boot_guard.confirm_healthy();
            confirmed = true;
            g_log.printf(bk::core::LogLevel::Info, "[boot] health confirmed\r\n");
        }
        rtos_delay_milliseconds(500);
    }
}

void monitor_task(void*) {
    for (;;) {
        g_monitor.poll();
        g_watchdog.kick_monitor(rtos_get_time());
        rtos_delay_milliseconds(1000);
    }
}

void wdt_guard_task(void*) {
    for (;;) {
        rtos_delay_milliseconds(1000);
        auto reason = g_watchdog.check(rtos_get_time());
        if (reason != bk::services::HangReason::None) {
            bk_reboot();
        }
    }
}

void led_blink_task(void*) {
    rtos_delay_milliseconds(200);
    for (;;) {
        g_gpio.write_pin(bk::config::kPinLedBlue, true);
        rtos_delay_milliseconds(bk::utils::kBatteryLedOnMs);
        g_gpio.write_pin(bk::config::kPinLedBlue, false);
        const uint32_t off_ms =
            bk::utils::battery_led_off_ms(g_monitor.battery_percent());
        rtos_delay_milliseconds(off_ms);
    }
}

}  // namespace

void bkr1_set_uart_rpc_active(bool active) {
    s_uart_rpc_active = active;
    g_log.set_uart_mirror(!active);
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
    g_dispatcher.init(deps);

    rtos_init_mutex(&g_rpc_mutex);
    g_watchdog.init(rtos_get_time());
    g_wifi.set_power_save(!g_boot_guard.is_safe_mode());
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
