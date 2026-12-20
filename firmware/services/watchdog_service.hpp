#ifndef BK_SERVICES_WATCHDOG_SERVICE_HPP
#define BK_SERVICES_WATCHDOG_SERVICE_HPP

#include <cstdint>

namespace bk::services {

enum class HangReason : uint8_t {
    None = 0,
    DispatchHang = 1,
    MonitorHang = 2,
};

/**
 * Software hang watchdog (header-only, constexpr-constructible, zero heap).
 *
 * Tracks two independent liveness signals:
 *  - Dispatch guard: armed while rpc_tcp/uart holds g_rpc_mutex inside a
 *    command handler. If a single call (or socket send) stays wedged longer
 *    than dispatch_hang_ms, the independent watchdog task reboots the SoC.
 *  - Monitor heartbeat: kicked periodically by monitor_task.
 */
class WatchdogService {
   public:
    static constexpr uint32_t kDefaultDispatchHangMs = 45000u;
    static constexpr uint32_t kDefaultMonitorHangMs = 60000u;

    constexpr WatchdogService() noexcept = default;

    void init(uint32_t now_ms,
              uint32_t dispatch_hang_ms = kDefaultDispatchHangMs,
              uint32_t monitor_hang_ms = kDefaultMonitorHangMs) noexcept {
        dispatch_hang_ms_ = dispatch_hang_ms;
        monitor_hang_ms_ = monitor_hang_ms;
        monitor_last_ms_ = now_ms;
        dispatch_start_ms_ = now_ms;
        dispatch_active_ = false;
        initialized_ = true;
    }

    void dispatch_enter(uint32_t now_ms) noexcept {
        dispatch_start_ms_ = now_ms;
        dispatch_active_ = true;
    }

    void dispatch_exit(uint32_t now_ms) noexcept {
        dispatch_active_ = false;
        dispatch_start_ms_ = now_ms;
    }

    void kick_monitor(uint32_t now_ms) noexcept {
        monitor_last_ms_ = now_ms;
    }

    HangReason check(uint32_t now_ms) const noexcept {
        if (!initialized_) return HangReason::None;
        if (dispatch_active_ &&
            static_cast<uint32_t>(now_ms - dispatch_start_ms_) >=
                dispatch_hang_ms_) {
            return HangReason::DispatchHang;
        }
        if (static_cast<uint32_t>(now_ms - monitor_last_ms_) >=
            monitor_hang_ms_) {
            return HangReason::MonitorHang;
        }
        return HangReason::None;
    }

    bool dispatch_active() const noexcept { return dispatch_active_; }

   private:
    volatile bool initialized_ = false;
    volatile bool dispatch_active_ = false;
    volatile uint32_t dispatch_start_ms_ = 0u;
    volatile uint32_t monitor_last_ms_ = 0u;
    uint32_t dispatch_hang_ms_ = kDefaultDispatchHangMs;
    uint32_t monitor_hang_ms_ = kDefaultMonitorHangMs;
};

}  // namespace bk::services

#endif  // BK_SERVICES_WATCHDOG_SERVICE_HPP
