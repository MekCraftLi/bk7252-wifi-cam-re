#include "monitor_service.hpp"

#include <cstring>

#include "../utils/battery.hpp"
#include "../utils/byte_order.hpp"

namespace bk::services {

void MonitorService::init(core::IGpioDriver* gpio, core::ISaradcDriver* adc,
                          core::IStorageDriver* storage,
                          core::IEventSink* events, uint16_t low_threshold_mv,
                          uint16_t hysteresis_mv) noexcept {
    gpio_ = gpio;
    adc_ = adc;
    storage_ = storage;
    events_ = events;
    low_threshold_mv_ = low_threshold_mv;
    hysteresis_mv_ = hysteresis_mv;
    battery_low_ = false;
    gpio_initialized_ = false;
    sd_initialized_ = false;
    prev_sd_mounted_ = false;
    battery_mv_ = 0u;
    battery_percent_ = 100u;
    std::memset(&snapshot_, 0, sizeof(snapshot_));
    std::memset(prev_inputs_, 0, sizeof(prev_inputs_));
}

void MonitorService::emit(core::RpcCmd evt, const uint8_t* payload,
                          size_t len) noexcept {
    if (events_ != nullptr) {
        events_->emit(evt, payload, len);
    }
}

void MonitorService::poll() noexcept {
    if (gpio_ != nullptr) {
        const uint8_t pins[4] = {
            config::kPinKeyMain, config::kPinKeySafeMode,
            config::kPinChargeStatus, config::kPinSdDetect};
        uint8_t levels[4];
        for (size_t i = 0; i < 4u; ++i) {
            levels[i] = gpio_->read_pin(pins[i]) ? 1u : 0u;
        }
        snapshot_.key_main = levels[0];
        snapshot_.key_safe_mode = levels[1];
        snapshot_.charge_status = levels[2];
        snapshot_.sd_detect = levels[3];

        if (!gpio_initialized_) {
            for (size_t i = 0; i < 4u; ++i) {
                prev_inputs_[i] = levels[i];
            }
            gpio_initialized_ = true;
        } else {
            for (size_t i = 0; i < 4u; ++i) {
                if (levels[i] != prev_inputs_[i]) {
                    prev_inputs_[i] = levels[i];
                    uint8_t payload[2] = {pins[i], levels[i]};
                    emit(core::RpcCmd::EvtGpioChange, payload,
                         sizeof(payload));
                }
            }
        }
    }

    if (storage_ != nullptr) {
        const bool mounted = storage_->is_mounted();
        if (!sd_initialized_) {
            prev_sd_mounted_ = mounted;
            sd_initialized_ = true;
        } else if (mounted != prev_sd_mounted_) {
            prev_sd_mounted_ = mounted;
            uint8_t payload[2] = {
                static_cast<uint8_t>(mounted ? 1u : 0u), 0u};
            emit(core::RpcCmd::EvtSdChange, payload, sizeof(payload));
        }
    }

    if (adc_ != nullptr) {
        core::BatteryReading reading{};
        if (adc_->read(config::kAdcBatteryChannel, reading) &&
            reading.valid != 0u) {
            battery_mv_ = reading.millivolts;
            battery_percent_ = utils::battery_percent_from_mv(
                reading.millivolts, snapshot_.charge_status != 0u);
            const uint32_t release_mv =
                static_cast<uint32_t>(low_threshold_mv_) + hysteresis_mv_;
            if (!battery_low_ &&
                reading.millivolts <= low_threshold_mv_) {
                battery_low_ = true;
                uint8_t payload[4];
                utils::wr16_le(payload + 0, reading.millivolts);
                payload[2] = 1u;
                payload[3] = 0u;
                emit(core::RpcCmd::EvtBatteryLow, payload, sizeof(payload));
            } else if (battery_low_ &&
                       static_cast<uint32_t>(reading.millivolts) >=
                           release_mv) {
                battery_low_ = false;
                uint8_t payload[4];
                utils::wr16_le(payload + 0, reading.millivolts);
                payload[2] = 0u;
                payload[3] = 0u;
                emit(core::RpcCmd::EvtBatteryLow, payload, sizeof(payload));
            }
        }
    }
}

}  // namespace bk::services
