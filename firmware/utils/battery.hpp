#ifndef BK_UTILS_BATTERY_HPP
#define BK_UTILS_BATTERY_HPP

#include <cstddef>
#include <cstdint>

namespace bk::utils {

struct BatteryPoint {
    uint16_t mv;
    uint8_t pct;
};

inline constexpr uint32_t kBatteryLedOnMs = 500u;
inline constexpr uint32_t kBatteryLedMaxOffMs = 1000u;
inline constexpr uint32_t kBatteryLedMinOffMs = 50u;
inline constexpr uint32_t kSafeModeLedOnMs = 80u;
inline constexpr uint32_t kSafeModeLedOffMs = 80u;

inline constexpr BatteryPoint kDischargeCurve[] = {
    {1612u, 0u},  {2348u, 5u},  {2452u, 10u}, {2502u, 20u},
    {2542u, 30u}, {2562u, 40u}, {2582u, 50u}, {2608u, 60u},
    {2644u, 70u}, {2670u, 80u}, {2684u, 90u}, {2740u, 100u},
};

inline constexpr BatteryPoint kChargeCurve[] = {
    {2500u, 0u},  {2760u, 5u},  {2805u, 15u}, {2840u, 40u},
    {2875u, 65u}, {2905u, 88u}, {2924u, 100u},
};

inline constexpr uint8_t interpolate_battery_curve(uint16_t mv,
                                                   const BatteryPoint* pts,
                                                   size_t count) noexcept {
    if (count == 0u) return 0u;
    if (mv <= pts[0].mv) return pts[0].pct;
    if (mv >= pts[count - 1u].mv) return pts[count - 1u].pct;
    for (size_t i = 0u; i + 1u < count; ++i) {
        if (mv <= pts[i + 1u].mv) {
            const uint32_t dv = pts[i + 1u].mv - pts[i].mv;
            const uint32_t dp = pts[i + 1u].pct - pts[i].pct;
            const uint32_t off = mv - pts[i].mv;
            return static_cast<uint8_t>(pts[i].pct + (off * dp + dv / 2u) / dv);
        }
    }
    return pts[count - 1u].pct;
}

inline constexpr uint8_t battery_percent_from_mv(uint16_t mv,
                                                 bool charging) noexcept {
    if (charging) {
        return interpolate_battery_curve(
            mv, kChargeCurve, sizeof(kChargeCurve) / sizeof(kChargeCurve[0]));
    }
    return interpolate_battery_curve(
        mv, kDischargeCurve,
        sizeof(kDischargeCurve) / sizeof(kDischargeCurve[0]));
}

/* LED stays ON for 500 ms; OFF interval scales linearly with battery %:
 * 100% -> 1000 ms, 20% -> 200 ms (clamped >= 50 ms so 0% still blinks). */
inline constexpr uint32_t battery_led_off_ms(uint8_t percent) noexcept {
    if (percent >= 100u) return kBatteryLedMaxOffMs;
    const uint32_t ms = static_cast<uint32_t>(percent) * 10u;
    return (ms < kBatteryLedMinOffMs) ? kBatteryLedMinOffMs : ms;
}

}  // namespace bk::utils

#endif  // BK_UTILS_BATTERY_HPP
