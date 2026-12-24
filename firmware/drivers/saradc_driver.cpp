#include "drivers/saradc_driver.hpp"

#include "config/board_config.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "arm_arch.h"
#include "drv_model_pub.h"
#include "rtos_pub.h"
#include "icu_pub.h"
#include "saradc_pub.h"
extern void temp_detect_pause_timer(void);
extern void temp_detect_restart_detect(void);
extern UINT32 saradc_check_busy(void);
extern float saradc_calculate(UINT16 adc_val);
}
#endif

namespace bk::drivers {

#ifndef BK_HOST_TEST
namespace {
constexpr uint32_t kAdcBase = config::kMmioSaradcBase;
constexpr uint32_t kAdcConfig0 = kAdcBase + 0u;
constexpr uint32_t kAdcConfig1 = kAdcBase + 1u * 4u;
constexpr uint32_t kAdcConfig2 = kAdcBase + 2u * 4u;
constexpr uint32_t kAdcState = kAdcBase + 3u * 4u;
constexpr uint32_t kAdcData = kAdcBase + 4u * 4u;
constexpr uint32_t kAdcConfig5 = kAdcBase + 5u * 4u;
constexpr uint32_t kAdcStart = (0x01u << 0);
constexpr uint32_t kAdcPwrXusPos = 2u;
constexpr uint32_t kAdcPwrXusMask = 0x07FFu;
constexpr uint32_t kAdcXtalFreqPos = 13u;
constexpr uint32_t kAdcXtalFreqMask = 0x7Fu;
constexpr uint32_t kAdcConfig1PreDivPos = 0u;
constexpr uint32_t kAdcConfig1PreDivMask = 0xFFu;
constexpr uint32_t kAdcConfig1SampleRatePos = 8u;
constexpr uint32_t kAdcConfig1SampleRateMask = 0xFFu;
constexpr uint32_t kAdcConfig1TargetNoPwd = (0x01u << 19);
constexpr uint32_t kAdcConfig1TargetNumPos = 20u;
constexpr uint32_t kAdcConfig1TargetNumMask = 0xFFFu;
constexpr uint32_t kAdcConfig2ChnlPos = 0u;
constexpr uint32_t kAdcConfig2ChnlMask = 0xFu;
constexpr uint32_t kAdcConfig2SumFilterPos = 8u;
constexpr uint32_t kAdcConfig2SumFilterMask = 0xFFu;
constexpr uint32_t kAdcConfig2SatCtrlPos = 16u;
constexpr uint32_t kAdcConfig2SatCtrlMask = 0x7u;
constexpr uint32_t kAdcConfig2SatEnable = (0x01u << 19);
constexpr uint32_t kAdcConfig2DropNumPos = 28u;
constexpr uint32_t kAdcConfig2DropNumMask = 0xFu;
constexpr uint32_t kAdcStateFifoEmpty = (0x01u << 30);
constexpr uint32_t kAdcStateIntClr = ((0x01u << 4) | (0x01u << 15) | (0x01u << 17));
constexpr uint32_t kAdcStateChnlEn = ((0x01u << 3) | (0x01u << 14) | (0x01u << 16));
constexpr uint32_t kAdcConfig5TimeoutPos = 0u;
constexpr uint32_t kAdcConfig5TimeoutMask = 0xFFFFFFu;
}  // namespace

static beken_mutex_t s_adc_mutex = nullptr;

static void saradc_reg_flush(void) {
    UINT32 value = REG_READ(kAdcState);
    value |= kAdcStateIntClr;
    REG_WRITE(kAdcState, value);
    for (int i = 0; i < 64; ++i) {
        value = REG_READ(kAdcState);
        if (value & kAdcStateFifoEmpty) break;
        (void)REG_READ(kAdcData);
    }
    for (int i = 0; i < 16; ++i) {
        value = REG_READ(kAdcState);
        value |= kAdcStateIntClr;
        REG_WRITE(kAdcState, value);
        if ((REG_READ(kAdcState) & kAdcStateIntClr) == 0u) break;

    }
}

/* Direct register conversion bypassing SDK drv_model: after low-voltage
 * sleep a lost temp_detect reference can leave the saradc device stuck in
 * DD_STATE_OPENED/use_cnt>0, making ddev_open() return DRV_FAILURE (-5)
 * forever even though the ADC hardware is usable. */
static bool saradc_reg_read(uint8_t channel, uint16_t* buf, size_t want) {
    UINT32 irq_bit = IRQ_SARADC_BIT;
    sddev_control(ICU_DEV_NAME, CMD_ICU_INT_DISABLE, &irq_bit);

    UINT32 clk_bit = PWD_SARADC_CLK_BIT;
    sddev_control(ICU_DEV_NAME, CMD_CLK_PWR_UP, &clk_bit);

    GLOBAL_INT_DECLARATION();
    GLOBAL_INT_DISABLE();
    UINT32 state = REG_READ(kAdcState);
    state &= ~kAdcStateChnlEn;
    state |= kAdcStateIntClr;
    REG_WRITE(kAdcState, state);
    saradc_reg_flush();

    UINT32 cfg1 = REG_READ(kAdcConfig1);
    cfg1 &= ~((kAdcConfig1PreDivMask << kAdcConfig1PreDivPos) |
              (kAdcConfig1TargetNumMask << kAdcConfig1TargetNumPos) |
              (kAdcConfig1SampleRateMask << kAdcConfig1SampleRatePos));
    cfg1 |= ((0x10u & kAdcConfig1PreDivMask) << kAdcConfig1PreDivPos) |
            ((0x20u & kAdcConfig1SampleRateMask)
             << kAdcConfig1SampleRatePos);
    cfg1 &= ~kAdcConfig1TargetNoPwd;
    REG_WRITE(kAdcConfig1, cfg1);

    UINT32 cfg2 = REG_READ(kAdcConfig2);
    cfg2 &= ~((kAdcConfig2ChnlMask << kAdcConfig2ChnlPos) |
              (kAdcConfig2SatCtrlMask << kAdcConfig2SatCtrlPos) |
              (kAdcConfig2DropNumMask << kAdcConfig2DropNumPos) |
              (kAdcConfig2SumFilterMask << kAdcConfig2SumFilterPos));
    cfg2 |= ((channel & kAdcConfig2ChnlMask) << kAdcConfig2ChnlPos) |
            ((4u & kAdcConfig2DropNumMask) << kAdcConfig2DropNumPos) |
            kAdcConfig2SatEnable |
            ((0x03u & kAdcConfig2SumFilterMask)
             << kAdcConfig2SumFilterPos);
    REG_WRITE(kAdcConfig2, cfg2);

    UINT32 cfg5 = REG_READ(kAdcConfig5);
    cfg5 &= ~(kAdcConfig5TimeoutMask << kAdcConfig5TimeoutPos);
    REG_WRITE(kAdcConfig5, cfg5);

    const UINT32 xtal_mhz = (CFG_XTAL_FREQUENCE / 1000000);
    UINT32 cfg0 = REG_READ(kAdcConfig0);
    cfg0 &= ~((kAdcXtalFreqMask << kAdcXtalFreqPos) |
              (kAdcPwrXusMask << kAdcPwrXusPos));
    cfg0 |= kAdcStart |
            ((xtal_mhz & kAdcXtalFreqMask)
             << kAdcXtalFreqPos) |
            ((32u & kAdcPwrXusMask) << kAdcPwrXusPos);
    REG_WRITE(kAdcConfig0, cfg0);

    state = REG_READ(kAdcState);
    state |= kAdcStateChnlEn;
    REG_WRITE(kAdcState, state);

    size_t got = 0u;
    for (uint32_t guard = 0u; got < want && guard < 200000u; ++guard) {
        state = REG_READ(kAdcState);
        if ((state & kAdcStateFifoEmpty) == 0u) {
            buf[got++] = static_cast<uint16_t>(REG_READ(kAdcData) & 0xFFFFu);
            guard = 0u;
        }
    }

    state = REG_READ(kAdcState);
    state &= ~kAdcStateChnlEn;
    state |= kAdcStateIntClr;
    REG_WRITE(kAdcState, state);
    saradc_reg_flush();
    const bool ok = got >= want;
    GLOBAL_INT_RESTORE();

    sddev_control(ICU_DEV_NAME, CMD_CLK_PWR_DOWN, &clk_bit);
    sddev_control(ICU_DEV_NAME, CMD_ICU_INT_ENABLE, &irq_bit);
    return ok;
}
#endif

void SaradcDriver::init() {
#ifndef BK_HOST_TEST
    if (s_adc_mutex == nullptr) {
        (void)rtos_init_mutex(&s_adc_mutex);
    }
#endif
    initialized_ = true;
}

bool SaradcDriver::read(uint8_t channel, core::BatteryReading& out) {
    out = core::BatteryReading{};
    out.channel = channel;
#ifndef BK_HOST_TEST
    if (!initialized_) init();
    if (s_adc_mutex != nullptr) {
        rtos_lock_mutex(&s_adc_mutex);
    }

    bool ok = false;
    uint16_t samples[5] = {0, 0, 0, 0, 0};
    for (int attempt = 0; attempt < 3 && !ok; ++attempt) {
        /* temp_detect and our battery sampler share SARADC. Pause its timer
         * briefly and let an in-flight conversion finish; bounded wait also
         * tolerates a stale busy flag left by LV-PS sleep. */
        temp_detect_pause_timer();
        const uint32_t t0 = rtos_get_time();
        while (saradc_check_busy() != 0u && (rtos_get_time() - t0) < 30u) {
            rtos_delay_milliseconds(1);
        }
        rtos_delay_milliseconds(2);

        ok = saradc_reg_read(channel, samples, 5u);
        temp_detect_restart_detect();
        if (!ok) rtos_delay_milliseconds(5);
    }

    if (!ok) {
        bk_printf("[adc] ch%u direct read failed\r\n",
                  static_cast<unsigned>(channel));
        if (s_adc_mutex != nullptr) {
            rtos_unlock_mutex(&s_adc_mutex);
        }
        return false;
    }

    /* Drop first sample and average the next four, matching SDK saradc_intf. */
    uint32_t sum = 0u;
    for (uint32_t i = 1u; i < 5u; ++i) sum += samples[i];
    uint16_t raw = static_cast<uint16_t>(sum / 4u);
    out.raw = raw;

    /* Prefer BK7252N factory-calibrated conversion when in a sane range. */
    uint32_t pin_mv = 0u;
    float cal_v = saradc_calculate(raw);
    if (cal_v >= 0.05f && cal_v <= 2.60f) {
        pin_mv = static_cast<uint32_t>(cal_v * 1000.0f);
    } else {
        pin_mv = (static_cast<uint32_t>(raw) * config::kAdcFullScaleMv) /
                 config::kAdcFullScaleCounts;
    }

    if (channel == config::kAdcBatteryChannel) {
        pin_mv *= config::kAdcBatteryDivider;
    }
    out.millivolts = static_cast<uint16_t>(pin_mv > 65535u ? 65535u : pin_mv);
    out.valid = 1;
    if (s_adc_mutex != nullptr) {
        rtos_unlock_mutex(&s_adc_mutex);
    }
    return true;
#else
    (void)channel;
    return false;
#endif
}

}  // namespace bk::drivers
