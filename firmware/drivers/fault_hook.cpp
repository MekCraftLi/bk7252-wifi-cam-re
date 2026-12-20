#include "drivers/fault_hook.hpp"

#include <cstring>

#include "config/storage_layout.hpp"
#include "utils/crc.hpp"

namespace bk::drivers {

static core::CrashRecord s_pending_crash;
static volatile uint32_t s_pending_flag = 0u;
static uint16_t s_last_cmd = 0u;

void FaultHook::init(core::IFlashBackend& flash) noexcept {
    flash_ = &flash;
    if (s_pending_flag == core::kCrashMagic) {
        s_pending_flag = 0u;
        s_pending_crash.crc32 = 0u;
        s_pending_crash.crc32 = utils::crc32(
            reinterpret_cast<const uint8_t*>(&s_pending_crash),
            sizeof(s_pending_crash) - sizeof(uint32_t));
        if (flash_->erase_sector(config::kCrashRecAddr) ==
            core::RpcStatus::Ok) {
            (void)flash_->write(
                config::kCrashRecAddr,
                reinterpret_cast<const uint8_t*>(&s_pending_crash),
                sizeof(s_pending_crash));
        }
    }
}

void FaultHook::set_last_cmd(uint16_t cmd, uint32_t) noexcept {
    s_last_cmd = cmd;
}

bool FaultHook::has_record() noexcept {
    core::CrashRecord rec{};
    return get_record(rec);
}

bool FaultHook::get_record(core::CrashRecord& out) noexcept {
    if (!flash_) return false;
    core::CrashRecord rec{};
    if (flash_->read(config::kCrashRecAddr, reinterpret_cast<uint8_t*>(&rec),
                     sizeof(rec)) != core::RpcStatus::Ok) {
        return false;
    }
    if (rec.magic != core::kCrashMagic) return false;
    uint32_t calc = utils::crc32(reinterpret_cast<const uint8_t*>(&rec),
                                 sizeof(rec) - sizeof(uint32_t));
    if (calc != rec.crc32) return false;
    out = rec;
    return true;
}

core::RpcStatus FaultHook::clear_record() noexcept {
    if (!flash_) return core::RpcStatus::BadArg;
    return flash_->erase_sector(config::kCrashRecAddr);
}

void FaultHook::record_trap(uint32_t trap_type, uint32_t pc, uint32_t lr,
                            uint32_t spsr) noexcept {
    std::memset(&s_pending_crash, 0, sizeof(s_pending_crash));
    s_pending_crash.magic = core::kCrashMagic;
    s_pending_crash.ver = core::kCrashVersion;
    s_pending_crash.exc_type = static_cast<uint16_t>(trap_type);
    s_pending_crash.last_cmd = s_last_cmd;
    s_pending_crash.pc = pc;
    s_pending_crash.lr = lr;
    s_pending_crash.spsr = spsr;
    s_pending_flag = core::kCrashMagic;
}

}  // namespace bk::drivers

#ifndef BK_HOST_TEST
extern "C" {
extern void __real_bk_trap_udef(void);
extern void __real_bk_trap_pabt(void);
extern void __real_bk_trap_dabt(void);

void __wrap_bk_trap_udef(void) {
    uint32_t lr = 0;
    asm volatile("mov %0, lr" : "=r"(lr));
    bk::drivers::FaultHook::record_trap(bk::core::kExcUdef, lr, lr, 0u);
    __real_bk_trap_udef();
}
void __wrap_bk_trap_pabt(void) {
    uint32_t lr = 0;
    asm volatile("mov %0, lr" : "=r"(lr));
    bk::drivers::FaultHook::record_trap(bk::core::kExcPabt, lr, lr, 0u);
    __real_bk_trap_pabt();
}
void __wrap_bk_trap_dabt(void) {
    uint32_t lr = 0;
    asm volatile("mov %0, lr" : "=r"(lr));
    bk::drivers::FaultHook::record_trap(bk::core::kExcDabt, lr, lr, 0u);
    __real_bk_trap_dabt();
}
}
#endif
