#include "drivers/saradc_driver.hpp"

#include "config/board_config.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "drv_model_pub.h"
#include "saradc_pub.h"
}
#endif

namespace bk::drivers {

void SaradcDriver::init() {
#ifndef BK_HOST_TEST
    initialized_ = true;
#endif
}

bool SaradcDriver::read(uint8_t channel, core::BatteryReading& out) {
    out = core::BatteryReading{};
    out.channel = channel;
#ifndef BK_HOST_TEST
    if (!initialized_) init();
    UINT32 status = 0;
    saradc_desc_t desc{};
    UINT16 buf[4] = {0};

    desc.channel = channel;
    desc.pData = buf;
    desc.data_buff_size = 4;
    desc.mode = (ADC_CONFIG_MODE_STEP << 0) | (ADC_CONFIG_MODE_4CLK_DELAY << 2);
    desc.has_data = 0;
    desc.all_done = 0;
    desc.pre_div = 0x05;
    desc.samp_rate = 0x20;
    desc.p_Int_Handler = nullptr;

    DD_HANDLE hdl = ddev_open(const_cast<char*>(SARADC_DEV_NAME), &status,
                              reinterpret_cast<UINT32>(&desc));
    if (hdl == DD_HANDLE_UNVALID) {
        return false;
    }

    for (uint32_t i = 0; i < 50000u; ++i) {
        if (desc.all_done) break;
    }
    ddev_close(hdl);

    if (!desc.has_data && !desc.all_done) {
        return false;
    }
    uint32_t sum = 0;
    uint32_t cnt = (desc.current_sample_data_cnt > 0u)
                       ? desc.current_sample_data_cnt
                       : 1u;
    if (cnt > 4u) cnt = 4u;
    for (uint32_t i = 0; i < cnt; ++i) sum += buf[i];
    uint16_t raw = static_cast<uint16_t>(sum / cnt);
    out.raw = raw;
    /* Approximate mV using BK7252N 2.4V internal reference (10-bit effective scale). */
    out.millivolts = static_cast<uint16_t>((static_cast<uint32_t>(raw) * 2400u) / 1024u);
    out.valid = true;
    return true;
#else
    (void)channel;
    return false;
#endif
}

}  // namespace bk::drivers
