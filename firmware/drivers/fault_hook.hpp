#ifndef BK_DRIVERS_FAULT_HOOK_HPP
#define BK_DRIVERS_FAULT_HOOK_HPP

#include <cstdint>

#include "core/interfaces.hpp"
#include "core/types.hpp"

namespace bk::drivers {

class FaultHook final {
   public:
    constexpr FaultHook() noexcept = default;

    void init(core::IFlashBackend& flash) noexcept;
    void set_last_cmd(uint16_t cmd, uint32_t seq) noexcept;
    bool has_record() noexcept;
    bool get_record(core::CrashRecord& out) noexcept;
    core::RpcStatus clear_record() noexcept;

    static void record_trap(uint32_t trap_type, uint32_t pc, uint32_t lr,
                            uint32_t cpsr) noexcept;

   private:
    core::IFlashBackend* flash_ = nullptr;
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_FAULT_HOOK_HPP
