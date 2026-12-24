#ifndef BK_DRIVERS_SDIO_STORAGE_HPP
#define BK_DRIVERS_SDIO_STORAGE_HPP

#include "core/interfaces.hpp"

namespace bk::drivers {

class SdioStorageDriver final : public core::IStorageDriver {
   public:
    constexpr SdioStorageDriver() noexcept = default;

    core::RpcStatus mount() override;
    void suspend_for_sleep() noexcept;
    bool is_mounted() override { return mounted_; }
    core::RpcStatus info(core::SdInfo& out) override;
    core::RpcStatus list(const char* dir, core::SdFileEntry* out,
                         size_t max_entries, size_t& out_count) override;
    core::RpcStatus file_size(const char* path, uint32_t& out_size) override;
    core::RpcStatus read_file(const char* path, uint32_t offset, uint8_t* out,
                              size_t len, size_t& out_read) override;
    core::RpcStatus write_file(const char* path, const uint8_t* data,
                               size_t len) override;
    core::RpcStatus delete_file(const char* path) override;

   private:
    core::RpcStatus ensure_active();
    bool host_driver_inited_ = false;
    bool active_ = false;
    bool suspended_ = false;
    bool mounted_ = false;
    uint32_t total_kb_ = 0u;
    uint32_t free_kb_ = 0u;
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_SDIO_STORAGE_HPP
