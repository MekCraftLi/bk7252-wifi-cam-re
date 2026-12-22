#include "drivers/gpio_driver.hpp"

#include "config/board_config.hpp"

namespace bk::drivers {

static inline volatile uint32_t& gpio_reg(uint8_t pin) noexcept {
    uint32_t addr = (pin < 32u)
                        ? (config::kMmioGpioBase + 4u * pin)
                        : (config::kMmioGpioBase + 0xC0u + 4u * (pin - 32u));
    return *reinterpret_cast<volatile uint32_t*>(addr);
}

static constexpr uint32_t kGpioModeInPu = 0x3Cu;
static constexpr uint32_t kGpioModeInPd = 0x2Cu;
static constexpr uint32_t kGpioModeOut = 0x00u;
static constexpr uint32_t kGpioBitInput = (1u << 0);
static constexpr uint32_t kGpioBitOutput = (1u << 1);

void GpioDriver::init() {
#ifndef BK_HOST_TEST
    /* Outputs: LED (blue) and IR LED, default off. */
    gpio_reg(config::kPinLedBlue) = kGpioModeOut;
    gpio_reg(config::kPinIrLed) = kGpioModeOut;

    /* Inputs with pull-up: keys, SD detect; pull-down: USB charge detect. */
    gpio_reg(config::kPinKeyMain) = kGpioModeInPu;
    gpio_reg(config::kPinKeySafeMode) = kGpioModeInPu;
    gpio_reg(config::kPinChargeStatus) = kGpioModeInPd;
    gpio_reg(config::kPinSdDetect) = kGpioModeInPu;
#endif
}

bool GpioDriver::read_pin(uint8_t pin) {
#ifndef BK_HOST_TEST
    if (pin >= 40u) return false;
    uint32_t v = gpio_reg(pin);
    /* Output-only pins have their input buffer disabled; report output latch. */
    if (pin == config::kPinLedBlue || pin == config::kPinIrLed) {
        return (v & kGpioBitOutput) != 0u;
    }
    return (v & kGpioBitInput) != 0u;
#else
    (void)pin;
    return false;
#endif
}

void GpioDriver::write_pin(uint8_t pin, bool level) {
#ifndef BK_HOST_TEST
    if (pin >= 40u) return;
    /* Only allow explicit output pins to prevent corrupting UART/Flash/RF mux. */
    if (pin == config::kPinLedBlue || pin == config::kPinIrLed) {
        gpio_reg(pin) = kGpioModeOut | (level ? kGpioBitOutput : 0u);
    }
#else
    (void)pin;
    (void)level;
#endif
}

void GpioDriver::set_mode_2nd_func(uint8_t pin, bool pull_up) {
#ifndef BK_HOST_TEST
    if (pin >= 40u) return;
    gpio_reg(pin) = pull_up ? 0x78u : 0x48u;
#else
    (void)pin;
    (void)pull_up;
#endif
}

}  // namespace bk::drivers
