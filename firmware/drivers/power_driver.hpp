#ifndef BK_DRIVERS_POWER_DRIVER_HPP
#define BK_DRIVERS_POWER_DRIVER_HPP

#include <cstdint>

namespace bk::drivers {

enum class WakeReason : uint8_t {
    Timeout = 0,
    Gpio = 1,
    Aborted = 2,
};

/**
 * Wraps BK7252N low-voltage tickless sleep (~90 uA with SRAM retention) using
 * AON RTC timer + GPIO wakeup. Safe to call only when Wi-Fi STA/AP is stopped.
 */
class PowerDriver final {
   public:
    using AbortFn = bool (*)(void* ctx);
    using PostTickFn = void (*)(uint32_t elapsed_ms, void* ctx);

    constexpr PowerDriver() noexcept = default;

    WakeReason lowvol_sleep_ms(uint32_t sleep_ms, uint8_t wake_gpio_pin,
                               AbortFn abort_fn, void* abort_ctx,
                               PostTickFn post_tick_fn, void* post_ctx);

    void resume_temp_detect();
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_POWER_DRIVER_HPP
