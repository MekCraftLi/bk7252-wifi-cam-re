#include "drivers/i2c1_driver.hpp"

#include "config/board_config.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "drv_model_pub.h"
#include "i2c_pub.h"
#include "rtos_pub.h"
}
#endif

namespace bk::drivers {

#ifndef BK_HOST_TEST
static inline volatile uint32_t& reg32(uint32_t addr) noexcept {
    return *reinterpret_cast<volatile uint32_t*>(addr);
}

static constexpr uint32_t kIcuPeriClkPwd = config::kMmioIcuBase + 0x08u;
static constexpr uint32_t kIcuIrqEnable = config::kMmioIcuBase + 0x40u;
static constexpr uint32_t kIcuPwdI2c1 = (1u << 2);

static constexpr uint32_t kI2cCfg = config::kMmioI2c1Base + 0x00u;
static constexpr uint32_t kI2cSta = config::kMmioI2c1Base + 0x04u;
static constexpr uint32_t kI2cDat = config::kMmioI2c1Base + 0x08u;

static constexpr uint32_t kCfgEn = (1u << 31);
static constexpr uint32_t kCfgInh = (1u << 29);
static constexpr uint32_t kCfgToe = (1u << 28);
static constexpr uint32_t kCfgIdleThre = (0x3u << 26);
static constexpr uint32_t kCfgByteNumMask = (0x3FFu << 16);

static constexpr uint32_t kStaSi = (1u << 0);
static constexpr uint32_t kStaIntModeMask = (0x3u << 6);
static constexpr uint32_t kStaAck = (1u << 8);
static constexpr uint32_t kStaStop = (1u << 9);
static constexpr uint32_t kStaStart = (1u << 10);

static void busy_delay_us(uint32_t us) {
    for (volatile uint32_t i = 0; i < us * 20u; ++i) {
    }
}

static bool wait_si(uint32_t& out_sta) {
    for (uint32_t i = 0; i < 100000u; ++i) {
        uint32_t st = reg32(kI2cSta);
        if ((st & kStaSi) != 0u) {
            out_sta = st;
            return true;
        }
    }
    out_sta = reg32(kI2cSta);
    return false;
}

static void send_stop(uint32_t st) {
    reg32(kI2cSta) = (st & ~(kStaStart | kStaSi)) | kStaStop;
    busy_delay_us(20u);
    for (uint32_t i = 0; i < 2000u; ++i) {
        if ((reg32(kI2cSta) & kStaStop) == 0u) break;
    }
}

static void mux_i2c1_pins() {
    /* BK7252N I2C1 = GPIO0 (SCL) / GPIO1 (SDA) 2nd func with pull-up */
    reg32(config::kMmioGpioBase + 0u * 4u) = 0x78u;
    reg32(config::kMmioGpioBase + 1u * 4u) = 0x78u;
    uint32_t fcfg0 = reg32(config::kMmioGpioBase + 0x80u);
    fcfg0 &= ~0x0Fu; /* func 0 = I2C1 on GPIO0/1 */
    reg32(config::kMmioGpioBase + 0x80u) = fcfg0;
}
#endif

void I2c1Driver::init() {
#ifndef BK_HOST_TEST
    if ((reg32(kI2cCfg) & kCfgEn) != 0u) {
        reg32(kI2cSta) |= kStaStop;
        reg32(kI2cCfg) = 0u;
        busy_delay_us(20u);
    }
    reg32(kIcuPeriClkPwd) &= ~kIcuPwdI2c1;
    reg32(kIcuIrqEnable) &= ~(1u << 2);  /* polling mode */
    mux_i2c1_pins();

    constexpr uint32_t freq_div = 0x13u; /* stock app.bin default for GC0312 */
    uint32_t cfg = (freq_div << 6) | (4u << 3) | (3u << 0) |
                   kCfgIdleThre | kCfgToe | kCfgInh;
    reg32(kI2cCfg) = cfg;
    reg32(kI2cSta) = 0u;
    reg32(kI2cCfg) = cfg | kCfgEn;
    busy_delay_us(20u);
    initialized_ = true;
#endif
}

bool I2c1Driver::probe(uint8_t addr7) {
#ifndef BK_HOST_TEST
    if (!initialized_) init();
    uint32_t cfg = (reg32(kI2cCfg) & ~kCfgByteNumMask);
    reg32(kI2cCfg) = cfg;
    reg32(kI2cDat) = static_cast<uint32_t>(addr7 << 1);
    uint32_t st = reg32(kI2cSta) & 0xFFFBu;
    reg32(kI2cSta) = st | kStaStart;
    if (!wait_si(st)) {
        send_stop(st);
        return false;
    }
    bool ack = (st & kStaAck) != 0u;
    send_stop(st);
    return ack;
#else
    (void)addr7;
    return false;
#endif
}

bool I2c1Driver::write_reg(uint8_t addr7, uint8_t reg, uint8_t value) {
#ifndef BK_HOST_TEST
    if (!initialized_) init();
    uint32_t cfg = (reg32(kI2cCfg) & ~kCfgByteNumMask) | (2u << 16);
    reg32(kI2cCfg) = cfg;
    reg32(kI2cDat) = static_cast<uint32_t>(addr7 << 1);
    uint32_t st = reg32(kI2cSta) & 0xFFFBu;
    reg32(kI2cSta) = st | kStaStart;
    if (!wait_si(st) || (st & kStaAck) == 0u) {
        send_stop(st);
        return false;
    }
    st &= ~(kStaStart | kStaIntModeMask);
    reg32(kI2cDat) = reg;
    reg32(kI2cDat) = value;
    reg32(kI2cSta) = st & ~kStaSi;
    bool ok = wait_si(st) && ((st & kStaAck) != 0u);
    send_stop(st);
    return ok;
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
    /* Write 1-byte register index */
    uint32_t cfg = (reg32(kI2cCfg) & ~kCfgByteNumMask) | (1u << 16);
    reg32(kI2cCfg) = cfg;
    reg32(kI2cDat) = static_cast<uint32_t>(addr7 << 1);
    uint32_t st = reg32(kI2cSta) & 0xFFFBu;
    reg32(kI2cSta) = st | kStaStart;
    if (!wait_si(st) || (st & kStaAck) == 0u) {
        send_stop(st);
        return false;
    }
    st &= ~(kStaStart | kStaIntModeMask);
    reg32(kI2cDat) = reg;
    reg32(kI2cSta) = st & ~kStaSi;
    if (!wait_si(st) || (st & kStaAck) == 0u) {
        send_stop(st);
        return false;
    }
    send_stop(st);
    busy_delay_us(10u);

    /* Read 1 byte */
    cfg = (reg32(kI2cCfg) & ~kCfgByteNumMask) | (1u << 16);
    reg32(kI2cCfg) = cfg;
    reg32(kI2cDat) = static_cast<uint32_t>((addr7 << 1) | 1u);
    st = reg32(kI2cSta) & 0xFFFBu;
    reg32(kI2cSta) = st | kStaStart;
    if (!wait_si(st) || (st & kStaAck) == 0u) {
        send_stop(st);
        return false;
    }
    st &= ~(kStaStart | kStaIntModeMask);
    reg32(kI2cSta) = st & ~kStaSi;
    if (!wait_si(st)) {
        send_stop(st);
        return false;
    }
    *value = static_cast<uint8_t>(reg32(kI2cDat) & 0xFFu);
    send_stop(st);
    return true;
#else
    (void)addr7;
    (void)reg;
    *value = 0;
    return false;
#endif
}

}  // namespace bk::drivers
