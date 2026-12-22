#ifndef BK_DRIVERS_WIFI_DRIVER_HPP
#define BK_DRIVERS_WIFI_DRIVER_HPP

#include <cstdint>

#include "core/types.hpp"

namespace bk::drivers {

struct WifiStatus {
    uint8_t mode = 0;       // 0=IDLE, 1=STA, 2=SOFTAP
    uint8_t connected = 0;
    int8_t rssi = 0;
    char ip[16] = {};
    uint8_t mac[6] = {};
    char ssid[33] = {};
};

class WifiDriver final {
   public:
    constexpr WifiDriver() noexcept = default;

    void start(const core::DeviceConfig& cfg);
    void stop();
    void poll(const core::DeviceConfig& cfg, bool allow_softap_fallback = true);
    void set_power_save(bool enable);
    bool power_save_enabled() const;
    void get_status(WifiStatus& out) const;
    bool is_ready() const;
    bool is_started() const;
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_WIFI_DRIVER_HPP
