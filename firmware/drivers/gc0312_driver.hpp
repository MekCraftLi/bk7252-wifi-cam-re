#ifndef BK_DRIVERS_GC0312_DRIVER_HPP
#define BK_DRIVERS_GC0312_DRIVER_HPP

#include <cstdint>

#include "core/interfaces.hpp"
#include "core/types.hpp"

namespace bk::drivers {

class Gc0312Driver final {
   public:
    constexpr Gc0312Driver() noexcept = default;

    void init(core::II2cDriver& i2c) noexcept;
    core::RpcStatus probe(core::CameraInfo& info);
    core::RpcStatus apply_init_table();
    core::RpcStatus set_flip(bool hflip, bool vflip);

   private:
    core::II2cDriver* i2c_ = nullptr;
    bool initialized_ = false;
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_GC0312_DRIVER_HPP
