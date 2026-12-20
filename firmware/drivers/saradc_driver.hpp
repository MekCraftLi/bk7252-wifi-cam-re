#ifndef BK_DRIVERS_SARADC_DRIVER_HPP
#define BK_DRIVERS_SARADC_DRIVER_HPP

#include "core/interfaces.hpp"

namespace bk::drivers {

class SaradcDriver final : public core::ISaradcDriver {
   public:
    constexpr SaradcDriver() noexcept = default;

    void init() override;
    bool read(uint8_t channel, core::BatteryReading& out) override;

   private:
    bool initialized_ = false;
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_SARADC_DRIVER_HPP
