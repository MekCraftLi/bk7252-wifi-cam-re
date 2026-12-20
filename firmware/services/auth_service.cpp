#include "auth_service.hpp"

#include <cstring>

namespace bk::services {
namespace {

bool ct_equal(const uint8_t* a, const uint8_t* b, size_t len) noexcept {
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; ++i) {
        diff = static_cast<uint8_t>(diff | (a[i] ^ b[i]));
    }
    return diff == 0u;
}

}  // namespace

void AuthService::init(const uint8_t* key, size_t key_len,
                       core::ITimeSource* time) noexcept {
    time_ = time;
    std::memset(key_, 0, sizeof(key_));
    key_len_ = 0u;
    authed_ = false;
    last_auth_seq_ = 0u;
    session_nonce_ = 0u;
    session_token_ = 0u;
    if (key != nullptr && key_len >= 16u && key_len <= sizeof(key_)) {
        std::memcpy(key_, key, key_len);
        key_len_ = key_len;
    }
}

uint32_t AuthService::generate_nonce() noexcept {
    uint32_t x = nonce_state_;
    const uint32_t t = (time_ != nullptr) ? time_->now_ms() : 0u;
    x ^= t + 0x9E3779B9u;
    x ^= (x << 13);
    x ^= (x >> 17);
    x ^= (x << 5);
    if (x == 0u) {
        x = 0x12345678u;
    }
    nonce_state_ = x;
    session_nonce_ = x;
    last_auth_seq_ = 0u;
    session_token_ = 0u;
    authed_ = false;
    return x;
}

core::RpcStatus AuthService::verify_tag(
    uint32_t nonce, const uint8_t* raw_frame,
    const core::FrameView& view) const noexcept {
    if (raw_frame == nullptr || view.auth_tag == nullptr) {
        return core::RpcStatus::AuthRequired;
    }
    if (view.payload_len > core::kRpcMaxPayload) {
        return core::RpcStatus::BadLen;
    }
    uint8_t expect[core::kRpcAuthTagBytes];
    const core::RpcStatus rc = core::compute_auth_tag(
        key_, key_len_, nonce, raw_frame,
        core::kRpcHeaderBytes + static_cast<size_t>(view.payload_len),
        expect);
    if (rc != core::RpcStatus::Ok) {
        return rc;
    }
    if (!ct_equal(expect, view.auth_tag, core::kRpcAuthTagBytes)) {
        return core::RpcStatus::AuthFail;
    }
    return core::RpcStatus::Ok;
}

core::RpcStatus AuthService::login(const uint8_t* raw_frame,
                                   const core::FrameView& view) noexcept {
    if (!has_key()) {
        /* No key configured: legacy behaviour accepts login without a tag. */
        authed_ = true;
        last_auth_seq_ = view.seq;
        session_token_ = (session_nonce_ ^ view.seq ^ 0xA5A5A5A5u) | 1u;
        return core::RpcStatus::Ok;
    }
    if ((view.flags & core::kRpcFlagAuth) == 0u ||
        view.auth_tag == nullptr) {
        return core::RpcStatus::AuthRequired;
    }
    const core::RpcStatus rc = verify_tag(session_nonce_, raw_frame, view);
    if (rc != core::RpcStatus::Ok) {
        return rc;
    }
    authed_ = true;
    last_auth_seq_ = view.seq;
    const uint32_t t = (time_ != nullptr) ? time_->now_ms() : 0u;
    session_token_ =
        (session_nonce_ ^ (view.seq + 0x9E3779B9u) ^ t) | 1u;
    return core::RpcStatus::Ok;
}

core::RpcStatus AuthService::verify_frame(const uint8_t* raw_frame,
                                          const core::FrameView& view,
                                          bool auth_required) noexcept {
    if (raw_frame == nullptr) {
        return core::RpcStatus::BadArg;
    }
    const bool has_tag = (view.flags & core::kRpcFlagAuth) != 0u &&
                         view.auth_tag != nullptr;
    if (has_tag && has_key()) {
        if (view.seq <= last_auth_seq_) {
            return core::RpcStatus::AuthFail; /* replay */
        }
        const core::RpcStatus rc =
            verify_tag(session_nonce_, raw_frame, view);
        if (rc != core::RpcStatus::Ok) {
            return rc;
        }
        last_auth_seq_ = view.seq;
        return core::RpcStatus::Ok;
    }
    if (auth_required) {
        return core::RpcStatus::AuthRequired;
    }
    return core::RpcStatus::Ok;
}

void AuthService::logout() noexcept {
    authed_ = false;
    last_auth_seq_ = 0u;
    session_token_ = 0u;
}

bool AuthService::is_dangerous_cmd(uint16_t cmd) noexcept {
    switch (cmd) {
        case core::to_u16(core::RpcCmd::Reboot):
        case core::to_u16(core::RpcCmd::FactoryReset):
        case core::to_u16(core::RpcCmd::OtaBegin):
        case core::to_u16(core::RpcCmd::OtaChunk):
        case core::to_u16(core::RpcCmd::OtaCommit):
        case core::to_u16(core::RpcCmd::OtaFromSd):
        case core::to_u16(core::RpcCmd::CfgSet):
        case core::to_u16(core::RpcCmd::CfgSave):
        case core::to_u16(core::RpcCmd::MemPoke):
            return true;
        default:
            return false;
    }
}

bool AuthService::is_dangerous_cmd(core::RpcCmd cmd) noexcept {
    return is_dangerous_cmd(core::to_u16(cmd));
}

}  // namespace bk::services
