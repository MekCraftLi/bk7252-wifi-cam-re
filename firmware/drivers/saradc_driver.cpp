#include "drivers/saradc_driver.hpp"

#include "config/board_config.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "drv_model_pub.h"
#include "rtos_pub.h"
#include "saradc_pub.h"
extern void saradc_config_param_init(saradc_desc_t* p_ADC_drv_desc);
extern void saradc_ensure_close(void);
extern UINT32 saradc_check_busy(void);
extern float saradc_calculate(UINT16 adc_val);
}
#endif

namespace bk::drivers {

#ifndef BK_HOST_TEST
static volatile bool s_adc_done = false;
static saradc_desc_t s_adc_desc;
static UINT16 s_adc_buf[8];
static beken_mutex_t s_adc_mutex = nullptr;

static void adc_isr_cb() {
    if (s_adc_desc.current_sample_data_cnt >= s_adc_desc.data_buff_size) {
        s_adc_done = true;
    }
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

    /* Retry several times in case temp_detect temporarily owns SARADC. */
    bool ok = false;
    bool recovered_busy = false;
    UINT32 last_status = 0;
    UINT32 last_busy = 0;
    DD_HANDLE last_hdl = DD_HANDLE_UNVALID;
    for (int attempt = 0; attempt < 9; ++attempt) {
        /* If SDK saradc_is_busy remains stuck at 1 after low-voltage sleep
         * (e.g. temp_detect or battery read interrupted mid-conversion),
         * ddev_open() fails forever and cached voltage becomes stale.
         * After giving a live temp_detect conversion time to finish, force
         * the SDK close path once to clear the stale busy flag and FIFO. */
        if (attempt >= 6 && !recovered_busy &&
            saradc_check_busy() != 0u) {
            saradc_ensure_close();
            recovered_busy = true;
            bk_printf("[adc] recovered stale busy state\r\n");
        }
        UINT32 status = 0;
        s_adc_done = false;
        saradc_config_param_init(&s_adc_desc);
        s_adc_desc.channel = channel;
        s_adc_desc.pData = s_adc_buf;
        s_adc_desc.data_buff_size = 6;
        s_adc_desc.current_read_data_cnt = 0;
        s_adc_desc.current_sample_data_cnt = 0;
        s_adc_desc.has_data = 0;
        s_adc_desc.all_done = 0;
        s_adc_desc.p_Int_Handler = adc_isr_cb;

        DD_HANDLE hdl = DD_HANDLE_UNVALID;
        GLOBAL_INT_DECLARATION();
        GLOBAL_INT_DISABLE();
        last_busy = saradc_check_busy();
        if (last_busy == 0u) {
            hdl = ddev_open(const_cast<char*>(SARADC_DEV_NAME), &status,
                            reinterpret_cast<UINT32>(&s_adc_desc));
        }
        GLOBAL_INT_RESTORE();
        last_hdl = hdl;
        last_status = status;

        if (hdl == DD_HANDLE_UNVALID || status != 0u) {
            if (hdl != DD_HANDLE_UNVALID) {
                ddev_close(hdl);
            }
            rtos_delay_milliseconds(15);
            continue;
        }

        for (int i = 0; i < 60; ++i) {
            if (s_adc_done || s_adc_desc.all_done) break;
            rtos_delay_milliseconds(2);
        }
        ddev_close(hdl);
        saradc_ensure_close();

        if (s_adc_done || s_adc_desc.has_data ||
            s_adc_desc.current_sample_data_cnt > 0) {
            ok = true;
            break;
        }
        rtos_delay_milliseconds(15);
    }

    if (!ok) {
        bk_printf("[adc] ch%u failed busy=%lu hdl=%lu st=%lu cnt=%lu has=%u done=%u\r\n",
                  static_cast<unsigned>(channel),
                  static_cast<unsigned long>(last_busy),
                  static_cast<unsigned long>(last_hdl),
                  static_cast<unsigned long>(last_status),
                  static_cast<unsigned long>(s_adc_desc.current_sample_data_cnt),
                  static_cast<unsigned>(s_adc_desc.has_data),
                  static_cast<unsigned>(s_adc_desc.all_done));
        if (s_adc_mutex != nullptr) {
            rtos_unlock_mutex(&s_adc_mutex);
        }
        return false;
    }

    uint32_t sum = 0;
    uint32_t cnt = (s_adc_desc.current_sample_data_cnt >= 5) ? 4u : 1u;
    uint32_t start = (s_adc_desc.current_sample_data_cnt >= 5) ? 1u : 0u;
    for (uint32_t i = 0; i < cnt; ++i) sum += s_adc_buf[start + i];
    uint16_t raw = static_cast<uint16_t>(sum / cnt);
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
