#ifndef BK_SERVICES_AUTH_SERVICE_HPP
#define BK_SERVICES_AUTH_SERVICE_HPP

#include <cstddef>
#include <cstdint>

#include "../core/interfaces.hpp"
#include "../core/rpc_codec.hpp"

namespace bk::services {

/* Nonce challenge generator, AUTH_LOGIN session state, per-frame HMAC-SHA256
 * auth_tag verification with replay guard (seq), and dangerous-cmd policy. */
class AuthService {
   public:
    constexpr AuthService() noexcept
        : time_(nullptr),
          key_len_(0u),
          session_nonce_(0u),
          last_auth_seq_(0u),
          session_token_(0u),
          nonce_state_(0x5A3C9617u),
          authed_(false),
          key_{} {}

    /* Key length must be 16..32 bytes; an invalid key clears auth state. */
    void init(const uint8_t* key, size_t key_len,
              core::ITimeSource* time = nullptr) noexcept;

    uint32_t generate_nonce() noexcept;
    uint32_t session_nonce() const noexcept { return session_nonce_; }
    uint32_t session_token() const noexcept { return session_token_; }
    uint32_t last_auth_seq() const noexcept { return last_auth_seq_; }
    bool is_authenticated() const noexcept { return authed_; }
    bool has_key() const noexcept { return key_len_ >= 16u; }

    core::RpcStatus login(const uint8_t* raw_frame,
                          const core::FrameView& view) noexcept;
    core::RpcStatus verify_frame(const uint8_t* raw_frame,
                                 const core::FrameView& view,
                                 bool auth_required) noexcept;
    void logout() noexcept;

    static bool is_dangerous_cmd(uint16_t cmd) noexcept;
    static bool is_dangerous_cmd(core::RpcCmd cmd) noexcept;

   private:
    core::RpcStatus verify_tag(uint32_t nonce, const uint8_t* raw_frame,
                               const core::FrameView& view) const noexcept;

    core::ITimeSource* time_;
    size_t key_len_;
    uint32_t session_nonce_;
    uint32_t last_auth_seq_;
    uint32_t session_token_;
    uint32_t nonce_state_;
    bool authed_;
    uint8_t key_[core::kCfgAuthKeyMax];
};

}  // namespace bk::services

#endif  // BK_SERVICES_AUTH_SERVICE_HPP
