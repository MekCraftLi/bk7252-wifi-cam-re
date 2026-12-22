#include "drivers/i2c1_driver.hpp"

#include "config/board_config.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "rtos_pub.h"
}
#endif

namespace bk::drivers {

#ifndef BK_HOST_TEST
namespace {

constexpr uint32_t kGpioModeInputPullUp = 0x3Cu;
constexpr uint32_t kGpioModeOutputLow = 0x00u;

inline volatile uint32_t* gpio_cfg_reg(uint8_t pin) {
    return reinterpret_cast<volatile uint32_t*>(config::kMmioGpioBase +
                                              static_cast<uint32_t>(pin) * 4u);
}

inline void i2c_delay() {
    for (volatile uint32_t i = 0; i < 60u; ++i) {
    }
}

inline void scl_release() {
    *gpio_cfg_reg(config::kPinI2c1Scl) = kGpioModeInputPullUp;
}

inline void scl_low() {
    *gpio_cfg_reg(config::kPinI2c1Scl) = kGpioModeOutputLow;
}

inline bool scl_read() {
    return (*gpio_cfg_reg(config::kPinI2c1Scl) & 1u) != 0u;
}

inline void scl_high() {
    scl_release();
    for (int w = 0; w < 200 && !scl_read(); ++w) {
        i2c_delay();
    }
    i2c_delay();
}

inline void sda_release() {
    *gpio_cfg_reg(config::kPinI2c1Sda) = kGpioModeInputPullUp;
}

inline void sda_low() {
    *gpio_cfg_reg(config::kPinI2c1Sda) = kGpioModeOutputLow;
}

inline bool sda_read() {
    return (*gpio_cfg_reg(config::kPinI2c1Sda) & 1u) != 0u;
}

void i2c_start() {
    sda_release();
    i2c_delay();
    scl_high();
    sda_low();
    i2c_delay();
    scl_low();
    i2c_delay();
}

void i2c_stop() {
    sda_low();
    i2c_delay();
    scl_high();
    sda_release();
    i2c_delay();
}

bool i2c_tx_byte(uint8_t byte) {
    for (int bit = 7; bit >= 0; --bit) {
        if ((byte & (1u << bit)) != 0u) {
            sda_release();
        } else {
            sda_low();
        }
        i2c_delay();
        scl_high();
        scl_low();
        i2c_delay();
    }
    sda_release();
    i2c_delay();
    scl_high();
    const bool ack = !sda_read();
    scl_low();
    i2c_delay();
    return ack;
}

uint8_t i2c_rx_byte(bool send_ack) {
    sda_release();
    uint8_t val = 0u;
    for (int bit = 7; bit >= 0; --bit) {
        i2c_delay();
        scl_high();
        if (sda_read()) {
            val |= static_cast<uint8_t>(1u << bit);
        }
        scl_low();
    }
    if (send_ack) {
        sda_low();
    } else {
        sda_release();
    }
    i2c_delay();
    scl_high();
    scl_low();
    sda_release();
    i2c_delay();
    return val;
}

}  // namespace
#endif

void I2c1Driver::init() {
#ifndef BK_HOST_TEST
    /* Ensure hardware I2C1 peripheral is disabled so GPIO20/21 act as open-drain GPIO. */
    *reinterpret_cast<volatile uint32_t*>(config::kMmioI2c1Base) = 0u;
    sda_release();
    scl_release();
    i2c_delay();
    /* Recover bus if a slave was left holding SDA low across sleep/reset. */
    for (int i = 0; i < 9 && !sda_read(); ++i) {
        scl_low();
        i2c_delay();
        scl_high();
    }
    i2c_stop();
    initialized_ = true;
#endif
}

bool I2c1Driver::probe(uint8_t addr7) {
#ifndef BK_HOST_TEST
    if (!initialized_) init();
    i2c_start();
    const bool ack = i2c_tx_byte(static_cast<uint8_t>(addr7 << 1));
    i2c_stop();
    return ack;
#else
    (void)addr7;
    return false;
#endif
}

bool I2c1Driver::write_reg(uint8_t addr7, uint8_t reg, uint8_t value) {
#ifndef BK_HOST_TEST
    if (!initialized_) init();
    for (int retry = 0; retry < 3; ++retry) {
        i2c_start();
        const bool ok = i2c_tx_byte(static_cast<uint8_t>(addr7 << 1)) &&
                        i2c_tx_byte(reg) && i2c_tx_byte(value);
        i2c_stop();
        if (ok) return true;
        rtos_delay_milliseconds(1);
    }
    return false;
#else
    (void)addr7;
    (void)reg;
    (void)value;
    return false;
#endif
}

bool I2c1Driver::read_reg(uint8_t addr7, uint8_t reg, uint8_t* value) {
    if (!value) return false;
#ifndef BK_HOST_TEST
    if (!initialized_) init();
    for (int retry = 0; retry < 3; ++retry) {
        i2c_start();
        const bool addr_ok = i2c_tx_byte(static_cast<uint8_t>(addr7 << 1)) &&
                             i2c_tx_byte(reg);
        i2c_stop();
        if (addr_ok) {
            i2c_delay();
            i2c_start();
            const bool rd_ok =
                i2c_tx_byte(static_cast<uint8_t>((addr7 << 1) | 0x01u));
            if (rd_ok) {
                *value = i2c_rx_byte(false);
                i2c_stop();
                return true;
            }
            i2c_stop();
        }
        rtos_delay_milliseconds(1);
    }
    return false;
#else
    (void)addr7;
    (void)reg;
    *value = 0;
    return false;
#endif
}

}  // namespace bk::drivers
