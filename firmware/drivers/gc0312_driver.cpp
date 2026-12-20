#include "drivers/gc0312_driver.hpp"

#include "config/board_config.hpp"
#include "config/gc0312_regs.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "rtos_pub.h"
}
#endif

namespace bk::drivers {

void Gc0312Driver::init(core::II2cDriver& i2c) noexcept {
    i2c_ = &i2c;
    initialized_ = false;
}

core::RpcStatus Gc0312Driver::probe(core::CameraInfo& info) {
    info = core::CameraInfo{};
    if (!i2c_) return core::RpcStatus::CamProbe;

    uint8_t id_h = 0, id_l = 0;
    if (!i2c_->read_reg(config::kGc0312I2cAddr7, 0xF0u, &id_h)) {
        return core::RpcStatus::I2cNack;
    }
    if (!i2c_->read_reg(config::kGc0312I2cAddr7, 0xF1u, &id_l)) {
        return core::RpcStatus::I2cNack;
    }
    info.chip_id = static_cast<uint16_t>((static_cast<uint16_t>(id_h) << 8) | id_l);
    info.i2c_addr = config::kGc0312I2cAddr7;
    info.detected = (info.chip_id == config::kGc0312ChipId) ? 1 : 0;
    info.width = 640;
    info.height = 480;
    info.format = 1; /* JPEG */
    info.max_frame_bytes = 40u * 1024u;
    return info.detected ? core::RpcStatus::Ok : core::RpcStatus::CamProbe;
}

core::RpcStatus Gc0312Driver::apply_init_table() {
    if (!i2c_) return core::RpcStatus::CamProbe;
    for (size_t i = 0; i < config::kGc0312InitCount; ++i) {
        uint8_t reg = config::kGc0312InitTable[i].reg;
        uint8_t val = config::kGc0312InitTable[i].val;
        if (!i2c_->write_reg(config::kGc0312I2cAddr7, reg, val)) {
#ifndef BK_HOST_TEST
            rtos_delay_milliseconds(1);
#endif
            if (!i2c_->write_reg(config::kGc0312I2cAddr7, reg, val)) {
                return core::RpcStatus::I2cNack;
            }
        }
    }
    initialized_ = true;
#ifndef BK_HOST_TEST
    rtos_delay_milliseconds(50);
#endif
    return core::RpcStatus::Ok;
}

core::RpcStatus Gc0312Driver::set_flip(bool hflip, bool vflip) {
    if (!i2c_) return core::RpcStatus::CamProbe;
    /* Switch to page 0, update reg 0x17 mirror/flip bits [1:0]. */
    if (!i2c_->write_reg(config::kGc0312I2cAddr7, 0xFEu, 0x00u)) {
        return core::RpcStatus::I2cNack;
    }
    uint8_t v = 0x14u;
    if (hflip) v |= 0x01u;
    if (vflip) v |= 0x02u;
    return i2c_->write_reg(config::kGc0312I2cAddr7, 0x17u, v)
               ? core::RpcStatus::Ok
               : core::RpcStatus::I2cNack;
}

}  // namespace bk::drivers
