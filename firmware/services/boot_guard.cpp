#include "boot_guard.hpp"

#include <cstddef>
#include <cstring>

#include "../config/storage_layout.hpp"
#include "../utils/crc.hpp"

namespace bk::services {

void BootGuardService::defaults() noexcept {
    std::memset(&state_, 0, sizeof(state_));
    state_.magic = core::kBootStateMagic;
    state_.ver = core::kBootStateVersion;
    state_.ota_state = core::BootOtaState::Idle;
    safe_mode_ = false;
}

void BootGuardService::init(core::IFlashBackend* flash) noexcept {
    flash_ = flash;
    defaults();
}

bool BootGuardService::is_valid(const core::BootState& st) noexcept {
    if (st.magic != core::kBootStateMagic ||
        st.ver != core::kBootStateVersion) {
        return false;
    }
    const uint32_t crc = utils::crc32(
        reinterpret_cast<const uint8_t*>(&st),
        offsetof(core::BootState, crc32));
    return crc == st.crc32;
}

core::RpcStatus BootGuardService::save() noexcept {
    if (flash_ == nullptr) {
        return core::RpcStatus::BadArg;
    }
    state_.magic = core::kBootStateMagic;
    state_.ver = core::kBootStateVersion;
    state_.crc32 = utils::crc32(
        reinterpret_cast<const uint8_t*>(&state_),
        offsetof(core::BootState, crc32));

    core::RpcStatus rc = flash_->erase_sector(config::kBootStateAddr);
    if (rc != core::RpcStatus::Ok) {
        return rc;
    }
    rc = flash_->write(config::kBootStateAddr,
                       reinterpret_cast<const uint8_t*>(&state_),
                       static_cast<uint32_t>(sizeof(state_)));
    if (rc != core::RpcStatus::Ok) {
        return rc;
    }
    core::BootState verify;
    rc = flash_->read(config::kBootStateAddr,
                      reinterpret_cast<uint8_t*>(&verify),
                      static_cast<uint32_t>(sizeof(verify)));
    if (rc != core::RpcStatus::Ok ||
        std::memcmp(&verify, &state_, sizeof(state_)) != 0) {
        return core::RpcStatus::Fs;
    }
    return core::RpcStatus::Ok;
}

core::RpcStatus BootGuardService::early_init(bool gpio12_pressed,
                                             uint32_t reset_reason,
                                             bool has_crash) noexcept {
    if (flash_ == nullptr) {
        defaults();
        return core::RpcStatus::BadArg;
    }

    core::BootState loaded;
    const core::RpcStatus rc = flash_->read(
        config::kBootStateAddr, reinterpret_cast<uint8_t*>(&loaded),
        static_cast<uint32_t>(sizeof(loaded)));
    if (rc == core::RpcStatus::Ok && is_valid(loaded)) {
        state_ = loaded;
    } else {
        defaults();
    }

    state_.last_reset_reason = reset_reason;
    if (state_.fail_cnt < 0xFFFFu) {
        state_.fail_cnt = static_cast<uint16_t>(state_.fail_cnt + 1u);
    }

    state_.safe_mode_flags = 0u;
    if (gpio12_pressed) {
        state_.safe_mode_flags |= core::kSafeFlagGpio12;
    }
    if (state_.fail_cnt >= core::kSafeFailThreshold) {
        state_.safe_mode_flags |= core::kSafeFlagFailCnt;
    }
    if (has_crash) {
        state_.safe_mode_flags |= core::kSafeFlagCrash;
    }

    safe_mode_ = (state_.safe_mode_flags &
                  (core::kSafeFlagGpio12 | core::kSafeFlagFailCnt |
                   core::kSafeFlagManual)) != 0u;
    return save();
}

void BootGuardService::enter_safe_mode(uint32_t flag) noexcept {
    state_.safe_mode_flags |= flag;
    safe_mode_ = true;
}

void BootGuardService::exit_safe_mode() noexcept {
    state_.safe_mode_flags &=
        ~(core::kSafeFlagManual | core::kSafeFlagGpio12 | core::kSafeFlagFailCnt);
    state_.fail_cnt = 0u;
    safe_mode_ = false;
}

core::RpcStatus BootGuardService::confirm_healthy() noexcept {
    bool dirty = false;
    if (state_.fail_cnt != 0u) {
        state_.fail_cnt = 0u;
        dirty = true;
    }
    if (state_.ota_state == core::BootOtaState::PendingConfirm) {
        state_.ota_state = core::BootOtaState::Confirmed;
        dirty = true;
    }
    return dirty ? save() : core::RpcStatus::Ok;
}

core::RpcStatus BootGuardService::set_ota_pending(const char* ver) noexcept {
    std::memset(state_.pending_ver, 0, sizeof(state_.pending_ver));
    if (ver != nullptr) {
        size_t n = std::strlen(ver);
        if (n >= sizeof(state_.pending_ver)) {
            n = sizeof(state_.pending_ver) - 1u;
        }
        std::memcpy(state_.pending_ver, ver, n);
    }
    state_.ota_state = core::BootOtaState::PendingConfirm;
    state_.fail_cnt = 0u;
    return save();
}

}  // namespace bk::services
