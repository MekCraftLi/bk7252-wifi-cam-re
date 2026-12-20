#ifndef BK_SERVICES_BOOT_GUARD_HPP
#define BK_SERVICES_BOOT_GUARD_HPP

#include <cstdint>

#include "../core/interfaces.hpp"
#include "../core/types.hpp"

namespace bk::services {

/* Boot fail counter, safe-mode flag and OTA confirmation state machine
 * persisted at 0x1FA000 ("BKST" record with CRC-32). */
class BootGuardService {
   public:
    constexpr BootGuardService() noexcept
        : flash_(nullptr), state_{}, safe_mode_(false) {}

    void init(core::IFlashBackend* flash) noexcept;

    core::RpcStatus early_init(bool gpio12_pressed, uint32_t reset_reason,
                               bool has_crash) noexcept;
    bool is_safe_mode() const noexcept { return safe_mode_; }
    core::RpcStatus confirm_healthy() noexcept;
    core::RpcStatus set_ota_pending(const char* ver) noexcept;
    core::RpcStatus save() noexcept;

    const core::BootState& state() const noexcept { return state_; }
    static bool is_valid(const core::BootState& st) noexcept;

   private:
    void defaults() noexcept;

    core::IFlashBackend* flash_;
    core::BootState state_;
    bool safe_mode_;
};

}  // namespace bk::services

#endif  // BK_SERVICES_BOOT_GUARD_HPP
