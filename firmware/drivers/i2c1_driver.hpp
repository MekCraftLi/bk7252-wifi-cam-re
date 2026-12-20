#ifndef BK_DRIVERS_I2C1_DRIVER_HPP
#define BK_DRIVERS_I2C1_DRIVER_HPP

#include "core/interfaces.hpp"

namespace bk::drivers {

class I2c1Driver final : public core::II2cDriver {
   public:
    constexpr I2c1Driver() noexcept = default;

    void init() override;
    bool probe(uint8_t addr7) override;
    bool write_reg(uint8_t addr7, uint8_t reg, uint8_t value) override;
    bool read_reg(uint8_t addr7, uint8_t reg, uint8_t* value) override;

   private:
    bool initialized_ = false;
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_I2C1_DRIVER_HPP
