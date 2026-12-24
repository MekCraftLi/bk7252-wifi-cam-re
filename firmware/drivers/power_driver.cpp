#include "drivers/power_driver.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "rtos_pub.h"
#include "arm_arch.h"
#include "sys_ctrl_pub.h"
#include "mcu_ps_pub.h"
#include "manual_ps_pub.h"
#include "rtc_reg_pub.h"
#include "wlan_ui_pub.h"
#include "temp_detect_pub.h"
#include "BkDriverWdg.h"

extern void sctrl_disable_rosc_timer(void);
extern void sctrl_enable_rosc_timer(UINT32 rosc_period);
extern void lv_ps_sleep(void);
extern PS_DEEP_WAKEUP_WAY lv_ps_wake_up_way;
extern void bk_wdg_reload(void);
extern void bk_task_wdt_feed(void);
extern UINT32 saradc_check_busy(void);
}
#endif

namespace bk::drivers {

namespace {
/* Matches VIF_STA in beken378/ip/lmac/src/vif/vif_mgmt.h without pulling LMAC headers into C++. */
constexpr uint8_t kVifSta = 0u;
}  // namespace

WakeReason PowerDriver::lowvol_sleep_ms(uint32_t sleep_ms,
                                          uint8_t wake_gpio_pin,
                                          AbortFn abort_fn, void* abort_ctx,
                                          PostTickFn post_tick_fn,
                                          void* post_ctx) {
#ifndef BK_HOST_TEST
    if (sleep_ms < 50u) {
        return WakeReason::Timeout;
    }
    if (abort_fn && abort_fn(abort_ctx)) {
        return WakeReason::Aborted;
    }

    /* Wait briefly for any in-flight temp_detect SARADC conversion to finish
     * before pausing temp_detect, avoiding a stuck saradc_is_busy=1 state. */
    for (int i = 0; i < 10 && saradc_check_busy() != 0u; ++i) {
        rtos_delay_milliseconds(2);
    }
    temp_detect_pause_timer();
    /* temp_detect_pause_timer() is asynchronous; give its task time to stop
     * the 1s timer and avoid starting a conversion right before sleep. */
    for (int i = 0; i < 20 && saradc_check_busy() != 0u; ++i) {
        rtos_delay_milliseconds(5);
        if ((i % 5) == 4) temp_detect_pause_timer();
    }
    rtos_delay_milliseconds(5);

    /* Ensure STA VIF & RF have settled into sleep before entering LV-PS. */
    for (int i = 0; i < 16; ++i) {
        if (bk_wlan_has_role(kVifSta) == 0u && sctrl_if_rf_sleep() != 0u &&
            sctrl_if_mcu_can_sleep() != 0u) {
            break;
        }
        if (abort_fn && abort_fn(abort_ctx)) {
            temp_detect_restart_detect();
            return WakeReason::Aborted;
        }
        rtos_delay_milliseconds(50);
    }

    if (abort_fn && abort_fn(abort_ctx)) {
        temp_detect_restart_detect();
        return WakeReason::Aborted;
    }

    if (bk_wlan_has_role(kVifSta) != 0u || sctrl_if_rf_sleep() == 0u) {
        /* Fallback safe timed wait if RF is still held busy. */
        const uint32_t chunks = (sleep_ms + 99u) / 100u;
        for (uint32_t i = 0; i < chunks; ++i) {
            if (abort_fn && abort_fn(abort_ctx)) {
                temp_detect_restart_detect();
                return WakeReason::Aborted;
            }
            rtos_delay_milliseconds(100);
        }
        temp_detect_restart_detect();
        return WakeReason::Timeout;
    }

    sctrl_clear_gpio_wakeup();
    if (wake_gpio_pin < 40u) {
        sctrl_add_gpio_wakeup(wake_gpio_pin, LOW_LEVEL);
    }

    /* Final SARADC/temp_detect quiesce right before LV-PS entry. */
    temp_detect_pause_timer();
    for (int i = 0; i < 20 && saradc_check_busy() != 0u; ++i) {
        rtos_delay_milliseconds(5);
        if ((i % 5) == 4) temp_detect_pause_timer();
    }
    rtos_delay_milliseconds(5);

    /* Initialize LV-PS clock divider & state while interrupts are enabled. */
    mcu_ps_init();
    bk_wdg_reload();

    bool woke_by_gpio = false;
    uint32_t elapsed_ms = 0u;

    GLOBAL_INT_DECLARATION();
    GLOBAL_INT_DISABLE();

    if (sctrl_if_mcu_can_sleep() != 0u) {
        const uint32_t rosc_ticks =
            (sleep_ms > 120000u) ? (120000u * 32u) : (sleep_ms * 32u);
        sctrl_disable_rosc_timer();
        sctrl_enable_rosc_timer(rosc_ticks);

        lv_ps_wake_up_way = PS_DEEP_WAKEUP_NULL;
        const uint64_t t0_us = rtc_reg_get_time_us();

        lv_ps_sleep();

        sctrl_disable_rosc_timer();
        const uint64_t t1_us = rtc_reg_get_time_us();
        if (t1_us > t0_us) {
            elapsed_ms = static_cast<uint32_t>((t1_us - t0_us) / 1000u);
        }
        if (elapsed_ms > 0u) {
            fclk_update_tick(static_cast<uint32_t>(BK_MS_TO_TICKS(elapsed_ms)));
        }
        woke_by_gpio = (lv_ps_wake_up_way == PS_DEEP_WAKEUP_GPIO);
    }

    if (post_tick_fn) {
        post_tick_fn(elapsed_ms, post_ctx);
    }
    bk_wdg_reload();
    bk_task_wdt_feed();

    GLOBAL_INT_RESTORE();

    /* Restore full DPLL MCLK divider immediately after wakeup. */
    mcu_ps_exit();
    sctrl_clear_gpio_wakeup();
    temp_detect_restart_detect();

    if (woke_by_gpio || (abort_fn && abort_fn(abort_ctx))) {
        return WakeReason::Gpio;
    }
    return WakeReason::Timeout;
#else
    (void)sleep_ms;
    (void)wake_gpio_pin;
    (void)abort_fn;
    (void)abort_ctx;
    (void)post_tick_fn;
    (void)post_ctx;
    return WakeReason::Timeout;
#endif
}

void PowerDriver::resume_temp_detect() {
#ifndef BK_HOST_TEST
    temp_detect_restart_detect();
#endif
}

}  // namespace bk::drivers
