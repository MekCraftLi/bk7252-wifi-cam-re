#ifndef BK_DRIVERS_FLASH_DRIVER_HPP
#define BK_DRIVERS_FLASH_DRIVER_HPP

#include "core/interfaces.hpp"

namespace bk::drivers {

class FlashDriver final : public core::IFlashBackend {
   public:
    constexpr FlashDriver() noexcept = default;

    core::RpcStatus read(uint32_t addr, uint8_t* out, uint32_t len) override;
    core::RpcStatus erase_sector(uint32_t addr) override;
    core::RpcStatus write(uint32_t addr, const uint8_t* data,
                          uint32_t len) override;
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_FLASH_DRIVER_HPP
