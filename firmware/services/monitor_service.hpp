#ifndef BK_SERVICES_MONITOR_SERVICE_HPP
#define BK_SERVICES_MONITOR_SERVICE_HPP

#include <cstddef>
#include <cstdint>

#include "../config/board_config.hpp"
#include "../core/interfaces.hpp"
#include "../core/types.hpp"

namespace bk::services {

/* Polled hardware monitor:
 *  - GPIO edge detector (key main, key safe mode, charge status, SD detect)
 *    -> EVT_GPIO_CHANGE payload: u8 pin, u8 level (2 B)
 *  - SD mount change -> EVT_SD_CHANGE payload: u8 mounted, u8 reserved (2 B)
 *  - SARADC battery-low alert with release hysteresis
 *    -> EVT_BATTERY_LOW payload: u16 LE mV, u8 low, u8 reserved (4 B)
 * The first poll establishes baselines (no spurious edge/mount events). */
class MonitorService {
   public:
    constexpr MonitorService() noexcept
        : gpio_(nullptr),
          adc_(nullptr),
          storage_(nullptr),
          events_(nullptr),
          low_threshold_mv_(config::kDefaultBatteryLowMv),
          hysteresis_mv_(config::kDefaultBatteryHysteresisMv),
          battery_low_(false),
          gpio_initialized_(false),
          sd_initialized_(false),
          prev_sd_mounted_(false),
          battery_mv_(0u),
          battery_percent_(100u),
          snapshot_{},
          prev_inputs_{} {}

    void init(core::IGpioDriver* gpio, core::ISaradcDriver* adc,
              core::IStorageDriver* storage, core::IEventSink* events,
              uint16_t low_threshold_mv = config::kDefaultBatteryLowMv,
              uint16_t hysteresis_mv =
                  config::kDefaultBatteryHysteresisMv) noexcept;

    void poll() noexcept;

    bool battery_low() const noexcept { return battery_low_; }
    uint16_t battery_mv() const noexcept { return battery_mv_; }
    uint8_t battery_percent() const noexcept { return battery_percent_; }
    bool charging() const noexcept { return snapshot_.charge_status != 0u; }
    const core::GpioSnapshot& snapshot() const noexcept { return snapshot_; }

   private:
    void emit(core::RpcCmd evt, const uint8_t* payload,
              size_t len) noexcept;

    core::IGpioDriver* gpio_;
    core::ISaradcDriver* adc_;
    core::IStorageDriver* storage_;
    core::IEventSink* events_;
    uint16_t low_threshold_mv_;
    uint16_t hysteresis_mv_;
    bool battery_low_;
    bool gpio_initialized_;
    bool sd_initialized_;
    bool prev_sd_mounted_;
    uint16_t battery_mv_;
    uint8_t battery_percent_;
    core::GpioSnapshot snapshot_;
    uint8_t prev_inputs_[4];
};

}  // namespace bk::services

#endif  // BK_SERVICES_MONITOR_SERVICE_HPP
