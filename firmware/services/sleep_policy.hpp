#ifndef BK_SERVICES_SLEEP_POLICY_HPP
#define BK_SERVICES_SLEEP_POLICY_HPP

#include <cstdint>

namespace bk::services {

struct SleepInputs {
    bool safe_mode;
    bool ota_receiving;
    bool stream_active;
    bool mode_key_held;
    bool sleep_enabled;
    uint32_t now_ms;
    uint32_t boot_ms;
    uint32_t boot_grace_ms;
    uint32_t ota_window_until_ms;
    uint32_t rpc_hold_until_ms;
    uint32_t mode_wake_hold_until_ms;
    uint32_t next_sample_ms;
    uint32_t next_push_ms;
};

/**
 * Pure sleep gating and sleep-duration calculation.
 * Ensures OTA / Safe Mode / active RPC / button-hold are never interrupted
 * by low-voltage sleep.
 */
class SleepPolicy {
   public:
    static bool deadline_active(uint32_t now_ms, uint32_t until_ms) noexcept {
        if (until_ms == 0u) return false;
        return static_cast<int32_t>(until_ms - now_ms) > 0;
    }

    static uint32_t remaining_ms(uint32_t now_ms, uint32_t target_ms) noexcept {
        const int32_t diff = static_cast<int32_t>(target_ms - now_ms);
        return (diff > 0) ? static_cast<uint32_t>(diff) : 0u;
    }

    static bool can_sleep(const SleepInputs& in) noexcept {
        if (!in.sleep_enabled) return false;
        if (in.safe_mode || in.ota_receiving || in.stream_active ||
            in.mode_key_held) {
            return false;
        }
        if (static_cast<uint32_t>(in.now_ms - in.boot_ms) < in.boot_grace_ms) {
            return false;
        }
        if (deadline_active(in.now_ms, in.ota_window_until_ms)) {
            return false;
        }
        if (deadline_active(in.now_ms, in.rpc_hold_until_ms)) {
            return false;
        }
        if (deadline_active(in.now_ms, in.mode_wake_hold_until_ms)) {
            return false;
        }
        return true;
    }

    static uint32_t next_sleep_ms(const SleepInputs& in,
                                  uint32_t max_sleep_ms) noexcept {
        if (!can_sleep(in)) return 0u;
        const uint32_t to_sample = remaining_ms(in.now_ms, in.next_sample_ms);
        const uint32_t to_push = remaining_ms(in.now_ms, in.next_push_ms);
        uint32_t d = (to_sample < to_push) ? to_sample : to_push;
        if (d > max_sleep_ms) d = max_sleep_ms;
        return d;
    }
};

}  // namespace bk::services

#endif  // BK_SERVICES_SLEEP_POLICY_HPP
