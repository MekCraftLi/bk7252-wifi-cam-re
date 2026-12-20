#ifndef BK_SERVICES_CONFIG_SERVICE_HPP
#define BK_SERVICES_CONFIG_SERVICE_HPP

#include <cstddef>
#include <cstdint>

#include "../core/interfaces.hpp"
#include "../core/types.hpp"

namespace bk::services {

/* A/B dual-sector CFG2 configuration store (0x1F8000 / 0x1F9000).
 * All persistent state is held in fixed members; no heap or large stack
 * buffers are used. Secrets are write-only via get_param/set_param. */
class ConfigService {
   public:
    constexpr ConfigService() noexcept
        : flash_(nullptr),
          active_slot_(-1),
          loaded_from_flash_(false),
          cfg_{},
          slot_a_{},
          slot_b_{},
          raw_{} {}

    void init(core::IFlashBackend* flash) noexcept;

    /* Loads newest valid slot; falls back to defaults when neither slot is
     * valid. Returns BadArg only when no backend was bound. */
    core::RpcStatus load() noexcept;
    /* Increments seq, serializes into the inactive slot, verifies readback. */
    core::RpcStatus save() noexcept;

    const core::DeviceConfig& config() const noexcept { return cfg_; }
    bool loaded_from_flash() const noexcept { return loaded_from_flash_; }
    int active_slot() const noexcept { return active_slot_; }

    /* RPC CFG_GET style lookup (LE integers / raw UTF-8 strings). Secret keys
     * (StaPsk, SoftApPsk, AuthKey) are never returned -> AuthFail. */
    core::RpcStatus get_param(core::ConfigKey key, uint8_t* out, size_t cap,
                              size_t& out_len) const noexcept;

    /* RPC CFG_SET style update; validates the complete resulting schema. */
    core::RpcStatus set_param(core::ConfigKey key, const uint8_t* val,
                              size_t len) noexcept;

    static void defaults(core::DeviceConfig& out) noexcept;
    static core::RpcStatus validate(const core::DeviceConfig& cfg) noexcept;
    static core::RpcStatus serialize(const core::DeviceConfig& cfg,
                                     uint8_t* out, size_t cap,
                                     size_t& out_len) noexcept;
    static core::RpcStatus deserialize(const uint8_t* in, size_t len,
                                       core::DeviceConfig& out) noexcept;

   private:
    core::IFlashBackend* flash_;
    int8_t active_slot_;
    bool loaded_from_flash_;
    core::DeviceConfig cfg_;
    core::DeviceConfig slot_a_;
    core::DeviceConfig slot_b_;
    uint8_t raw_[sizeof(core::DeviceConfig)];
};

}  // namespace bk::services

#endif  // BK_SERVICES_CONFIG_SERVICE_HPP
