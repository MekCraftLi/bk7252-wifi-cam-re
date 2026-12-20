#include "drivers/flash_driver.hpp"

#include "config/storage_layout.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "BkDriverFlash.h"
extern int bk_flash_abs_addr_read(unsigned int off_set, unsigned char* outBuffer,
                                  unsigned int size);
extern int bk_flash_abs_addr_erase(unsigned int flashOffset, unsigned int size);
extern int bk_flash_abs_addr_write(unsigned int off_set,
                                   const unsigned char* inBuffer,
                                   unsigned int size, unsigned char eraseflag);
}
#endif

namespace bk::drivers {

static constexpr uint32_t kFlashSectorSize = 0x1000u;

core::RpcStatus FlashDriver::read(uint32_t addr, uint8_t* out, uint32_t len) {
    if (!out || len == 0u) return core::RpcStatus::BadArg;
    if (addr >= config::kFlashTotalSize ||
        len > config::kFlashTotalSize - addr) {
        return core::RpcStatus::AddrNotAllowed;
    }
#ifndef BK_HOST_TEST
    return (bk_flash_abs_addr_read(addr, out, len) == 0)
               ? core::RpcStatus::Ok
               : core::RpcStatus::Fs;
#else
    return core::RpcStatus::Ok;
#endif
}

core::RpcStatus FlashDriver::erase_sector(uint32_t addr) {
    if ((addr & (kFlashSectorSize - 1u)) != 0u) {
        return core::RpcStatus::BadArg;
    }
    if (!config::is_allowed_range(addr, kFlashSectorSize)) {
        return core::RpcStatus::AddrNotAllowed;
    }
#ifndef BK_HOST_TEST
    return (bk_flash_abs_addr_erase(addr, kFlashSectorSize) == 0)
               ? core::RpcStatus::Ok
               : core::RpcStatus::Fs;
#else
    return core::RpcStatus::Ok;
#endif
}

core::RpcStatus FlashDriver::write(uint32_t addr, const uint8_t* data,
                                   uint32_t len) {
    if (!data || len == 0u) return core::RpcStatus::BadArg;
    if (!config::is_allowed_range(addr, len)) {
        return core::RpcStatus::AddrNotAllowed;
    }
#ifndef BK_HOST_TEST
    return (bk_flash_abs_addr_write(addr, data, len, 0) == 0)
               ? core::RpcStatus::Ok
               : core::RpcStatus::Fs;
#else
    return core::RpcStatus::Ok;
#endif
}

}  // namespace bk::drivers
