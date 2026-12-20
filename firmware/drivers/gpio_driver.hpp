#ifndef BK_DRIVERS_GPIO_DRIVER_HPP
#define BK_DRIVERS_GPIO_DRIVER_HPP

#include "core/interfaces.hpp"

namespace bk::drivers {

class GpioDriver final : public core::IGpioDriver {
   public:
    constexpr GpioDriver() noexcept = default;

    void init() override;
    bool read_pin(uint8_t pin) override;
    void write_pin(uint8_t pin, bool level) override;
    void set_mode_2nd_func(uint8_t pin, bool pull_up);
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_GPIO_DRIVER_HPP
