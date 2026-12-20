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
static DD_HANDLE s_i2c_hdl = DD_HANDLE_UNVALID;
static I2C_OP_ST s_i2c_op;
#endif

void I2c1Driver::init() {
#ifndef BK_HOST_TEST
    if (s_i2c_hdl != DD_HANDLE_UNVALID) {
        initialized_ = true;
        return;
    }
    UINT32 status = 0u;
    UINT32 oflag = 0u;
    s_i2c_hdl = ddev_open(const_cast<char*>(I2C1_DEV_NAME), &status, oflag);
    if (s_i2c_hdl != DD_HANDLE_UNVALID) {
        UINT32 io_output_en = 1u;
        ddev_control(s_i2c_hdl, I2C1_CMD_SET_IO_OUTPUT, &io_output_en);
        initialized_ = true;
    }
#endif
}

bool I2c1Driver::probe(uint8_t addr7) {
#ifndef BK_HOST_TEST
    uint8_t dummy = 0u;
    return read_reg(addr7, 0xF0u, &dummy);
#else
    (void)addr7;
    return false;
#endif
}

bool I2c1Driver::write_reg(uint8_t addr7, uint8_t reg, uint8_t value) {
#ifndef BK_HOST_TEST
    if (!initialized_) init();
    if (s_i2c_hdl == DD_HANDLE_UNVALID) return false;
    s_i2c_op.salve_id = addr7;
    s_i2c_op.op_addr = reg;
    s_i2c_op.addr_width = ADDR_WIDTH_8;
    UINT8 data = value;
    for (int retry = 0; retry < 5; ++retry) {
        UINT32 rc = ddev_write(s_i2c_hdl, reinterpret_cast<char*>(&data), 1u,
                               reinterpret_cast<UINT32>(&s_i2c_op));
        if (rc == 0u) return true;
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
    if (s_i2c_hdl == DD_HANDLE_UNVALID) return false;
    s_i2c_op.salve_id = addr7;
    s_i2c_op.op_addr = reg;
    s_i2c_op.addr_width = ADDR_WIDTH_8;
    UINT8 data = 0u;
    for (int retry = 0; retry < 5; ++retry) {
        UINT32 rc = ddev_read(s_i2c_hdl, reinterpret_cast<char*>(&data), 1u,
                              reinterpret_cast<UINT32>(&s_i2c_op));
        if (rc == 0u) {
            *value = data;
            return true;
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
