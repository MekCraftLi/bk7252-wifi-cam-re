#include "config_service.hpp"

#include <cstring>

#include "../config/app_config.hpp"
#include "../config/board_config.hpp"
#include "../config/storage_layout.hpp"
#include "../utils/byte_order.hpp"
#include "../utils/crc.hpp"

namespace bk::services {
namespace {

bool is_nul_terminated(const char* s, size_t cap) noexcept {
    for (size_t i = 0; i < cap; ++i) {
        if (s[i] == '\0') {
            return true;
        }
    }
    return false;
}

void copy_cstr(char* dst, size_t cap, const char* src) noexcept {
    if (dst == nullptr || cap == 0u) {
        return;
    }
    std::memset(dst, 0, cap);
    if (src == nullptr) {
        return;
    }
    size_t n = std::strlen(src);
    if (n >= cap) {
        n = cap - 1u;
    }
    std::memcpy(dst, src, n);
}

}  // namespace

void ConfigService::init(core::IFlashBackend* flash) noexcept {
    flash_ = flash;
    active_slot_ = -1;
    loaded_from_flash_ = false;
    defaults(cfg_);
    std::memset(raw_, 0, sizeof(raw_));
}

void ConfigService::defaults(core::DeviceConfig& out) noexcept {
    std::memset(&out, 0, sizeof(out));
    out.magic[0] = core::kCfgMagic0;
    out.magic[1] = core::kCfgMagic1;
    out.magic[2] = core::kCfgMagic2;
    out.magic[3] = core::kCfgMagic3;
    out.version = core::kCfgVersion;
    out.reserved0 = 0u;
    out.seq = 0u;
    out.uart_baud = config::kDefaultUartBaud;
    out.rpc_port = config::kDefaultTcpPort;
    out.sta_timeout_s = config::kDefaultStaTimeoutS;
    out.log_level = static_cast<uint8_t>(core::LogLevel::Info);
    out.uart_mirror = 1u;
    out.auth_required = 0u;
    out.auth_key_len = 0u;
    out.sta_ssid[0] = '\0';
    out.sta_psk[0] = '\0';
    out.softap_psk[0] = '\0';
    copy_cstr(out.device_id, sizeof(out.device_id), "bkr1-001");
    out.battery_low_mv = config::kDefaultBatteryLowMv;
    out.pad[0] = 0u;
    out.pad[1] = 0u;
    out.pad[2] = 0u;
    out.crc32 = 0u;
}

core::RpcStatus ConfigService::validate(
    const core::DeviceConfig& cfg) noexcept {
    if (cfg.magic[0] != core::kCfgMagic0 ||
        cfg.magic[1] != core::kCfgMagic1 ||
        cfg.magic[2] != core::kCfgMagic2 ||
        cfg.magic[3] != core::kCfgMagic3) {
        return core::RpcStatus::BadArg;
    }
    if (cfg.version != core::kCfgVersion || cfg.reserved0 != 0u) {
        return core::RpcStatus::BadArg;
    }
    if (cfg.uart_baud < 9600u || cfg.uart_baud > 2000000u) {
        return core::RpcStatus::BadArg;
    }
    if (cfg.rpc_port == 0u) {
        return core::RpcStatus::BadArg;
    }
    if (cfg.sta_timeout_s < 5u || cfg.sta_timeout_s > 300u) {
        return core::RpcStatus::BadArg;
    }
    if (cfg.log_level > core::kLogLevelMax) {
        return core::RpcStatus::BadArg;
    }
    if (cfg.uart_mirror > 1u || cfg.auth_required > 1u) {
        return core::RpcStatus::BadArg;
    }
    if (!(cfg.auth_key_len == 0u ||
          (cfg.auth_key_len >= 16u &&
           cfg.auth_key_len <= core::kCfgAuthKeyMax))) {
        return core::RpcStatus::BadArg;
    }
    if (cfg.auth_required != 0u && cfg.auth_key_len == 0u) {
        return core::RpcStatus::BadArg;
    }
    if (cfg.battery_low_mv < 2500u || cfg.battery_low_mv > 4200u) {
        return core::RpcStatus::BadArg;
    }
    if (!is_nul_terminated(cfg.sta_ssid, sizeof(cfg.sta_ssid)) ||
        !is_nul_terminated(cfg.sta_psk, sizeof(cfg.sta_psk)) ||
        !is_nul_terminated(cfg.softap_psk, sizeof(cfg.softap_psk)) ||
        !is_nul_terminated(cfg.device_id, sizeof(cfg.device_id))) {
        return core::RpcStatus::BadArg;
    }
    return core::RpcStatus::Ok;
}

core::RpcStatus ConfigService::serialize(const core::DeviceConfig& cfg,
                                         uint8_t* out, size_t cap,
                                         size_t& out_len) noexcept {
    if (out == nullptr || cap < sizeof(core::DeviceConfig)) {
        return core::RpcStatus::BadLen;
    }
    const core::RpcStatus rc = validate(cfg);
    if (rc != core::RpcStatus::Ok) {
        return rc;
    }
    core::DeviceConfig tmp = cfg;
    tmp.pad[0] = 0u;
    tmp.pad[1] = 0u;
    tmp.pad[2] = 0u;
    tmp.crc32 = utils::crc32(
        reinterpret_cast<const uint8_t*>(&tmp),
        offsetof(core::DeviceConfig, crc32));
    std::memcpy(out, &tmp, sizeof(tmp));
    out_len = sizeof(tmp);
    return core::RpcStatus::Ok;
}

core::RpcStatus ConfigService::deserialize(const uint8_t* in, size_t len,
                                           core::DeviceConfig& out) noexcept {
    if (in == nullptr || len < sizeof(core::DeviceConfig)) {
        return core::RpcStatus::BadLen;
    }
    const uint32_t stored_crc = utils::rd32_le(
        in + offsetof(core::DeviceConfig, crc32));
    const uint32_t calc_crc = utils::crc32(
        in, offsetof(core::DeviceConfig, crc32));
    if (stored_crc != calc_crc) {
        return core::RpcStatus::BadCrc;
    }
    core::DeviceConfig tmp;
    std::memcpy(&tmp, in, sizeof(tmp));
    const core::RpcStatus rc = validate(tmp);
    if (rc != core::RpcStatus::Ok) {
        return rc;
    }
    out = tmp;
    return core::RpcStatus::Ok;
}

core::RpcStatus ConfigService::load() noexcept {
    if (flash_ == nullptr) {
        defaults(cfg_);
        active_slot_ = -1;
        loaded_from_flash_ = false;
        return core::RpcStatus::BadArg;
    }

    bool ok_a = false;
    bool ok_b = false;

    if (flash_->read(config::kCfgSlotAAddr, raw_,
                     static_cast<uint32_t>(sizeof(raw_))) ==
        core::RpcStatus::Ok) {
        ok_a = deserialize(raw_, sizeof(raw_), slot_a_) == core::RpcStatus::Ok;
    }
    if (flash_->read(config::kCfgSlotBAddr, raw_,
                     static_cast<uint32_t>(sizeof(raw_))) ==
        core::RpcStatus::Ok) {
        ok_b = deserialize(raw_, sizeof(raw_), slot_b_) == core::RpcStatus::Ok;
    }

    if (!ok_a && !ok_b) {
        defaults(cfg_);
        active_slot_ = -1;
        loaded_from_flash_ = false;
        return core::RpcStatus::Ok;
    }
    if (ok_a &&
        (!ok_b ||
         static_cast<int32_t>(slot_a_.seq - slot_b_.seq) >= 0)) {
        cfg_ = slot_a_;
        active_slot_ = 0;
    } else {
        cfg_ = slot_b_;
        active_slot_ = 1;
    }
    loaded_from_flash_ = true;
    return core::RpcStatus::Ok;
}

core::RpcStatus ConfigService::save() noexcept {
    if (flash_ == nullptr) {
        return core::RpcStatus::BadArg;
    }
    const uint32_t old_seq = cfg_.seq;
    cfg_.seq = old_seq + 1u;

    size_t out_len = 0u;
    core::RpcStatus rc = serialize(cfg_, raw_, sizeof(raw_), out_len);
    if (rc != core::RpcStatus::Ok) {
        cfg_.seq = old_seq;
        return rc;
    }

    const int8_t next_slot = (active_slot_ == 0) ? 1 : 0;
    const uint32_t next_addr =
        (next_slot == 0) ? config::kCfgSlotAAddr : config::kCfgSlotBAddr;

    rc = flash_->erase_sector(next_addr);
    if (rc != core::RpcStatus::Ok) {
        cfg_.seq = old_seq;
        return rc;
    }
    rc = flash_->write(next_addr, raw_, static_cast<uint32_t>(out_len));
    if (rc != core::RpcStatus::Ok) {
        cfg_.seq = old_seq;
        return rc;
    }
    rc = flash_->read(next_addr, reinterpret_cast<uint8_t*>(&slot_a_),
                      static_cast<uint32_t>(out_len));
    if (rc != core::RpcStatus::Ok ||
        std::memcmp(raw_, &slot_a_, out_len) != 0) {
        cfg_.seq = old_seq;
        return core::RpcStatus::Fs;
    }

    active_slot_ = next_slot;
    loaded_from_flash_ = true;
    return core::RpcStatus::Ok;
}

core::RpcStatus ConfigService::get_param(core::ConfigKey key, uint8_t* out,
                                         size_t cap,
                                         size_t& out_len) const noexcept {
    if (out == nullptr) {
        return core::RpcStatus::BadArg;
    }
    out_len = 0u;
    switch (key) {
        case core::ConfigKey::UartBaud:
            if (cap < 4u) return core::RpcStatus::BadLen;
            utils::wr32_le(out, cfg_.uart_baud);
            out_len = 4u;
            return core::RpcStatus::Ok;
        case core::ConfigKey::LogLevel:
            if (cap < 1u) return core::RpcStatus::BadLen;
            out[0] = cfg_.log_level;
            out_len = 1u;
            return core::RpcStatus::Ok;
        case core::ConfigKey::UartMirror:
            if (cap < 1u) return core::RpcStatus::BadLen;
            out[0] = cfg_.uart_mirror;
            out_len = 1u;
            return core::RpcStatus::Ok;
        case core::ConfigKey::AuthRequired:
            if (cap < 1u) return core::RpcStatus::BadLen;
            out[0] = cfg_.auth_required;
            out_len = 1u;
            return core::RpcStatus::Ok;
        case core::ConfigKey::RpcPort:
            if (cap < 2u) return core::RpcStatus::BadLen;
            utils::wr16_le(out, cfg_.rpc_port);
            out_len = 2u;
            return core::RpcStatus::Ok;
        case core::ConfigKey::StaTimeoutS:
            if (cap < 2u) return core::RpcStatus::BadLen;
            utils::wr16_le(out, cfg_.sta_timeout_s);
            out_len = 2u;
            return core::RpcStatus::Ok;
        case core::ConfigKey::BatteryLowMv:
            if (cap < 2u) return core::RpcStatus::BadLen;
            utils::wr16_le(out, cfg_.battery_low_mv);
            out_len = 2u;
            return core::RpcStatus::Ok;
        case core::ConfigKey::StaSsid: {
            const size_t n = std::strlen(cfg_.sta_ssid);
            if (cap < n) return core::RpcStatus::BadLen;
            std::memcpy(out, cfg_.sta_ssid, n);
            out_len = n;
            return core::RpcStatus::Ok;
        }
        case core::ConfigKey::DeviceId: {
            const size_t n = std::strlen(cfg_.device_id);
            if (cap < n) return core::RpcStatus::BadLen;
            std::memcpy(out, cfg_.device_id, n);
            out_len = n;
            return core::RpcStatus::Ok;
        }
        /* Write-only secrets: never echo back. */
        case core::ConfigKey::StaPsk:
        case core::ConfigKey::SoftApPsk:
        case core::ConfigKey::AuthKey:
            return core::RpcStatus::AuthFail;
        default:
            return core::RpcStatus::BadArg;
    }
}

core::RpcStatus ConfigService::set_param(core::ConfigKey key,
                                         const uint8_t* val,
                                         size_t len) noexcept {
    if (len != 0u && val == nullptr) {
        return core::RpcStatus::BadArg;
    }
    core::DeviceConfig next = cfg_;
    switch (key) {
        case core::ConfigKey::UartBaud:
            if (len != 4u) return core::RpcStatus::BadLen;
            next.uart_baud = utils::rd32_le(val);
            break;
        case core::ConfigKey::LogLevel:
            if (len != 1u) return core::RpcStatus::BadLen;
            next.log_level = val[0];
            break;
        case core::ConfigKey::UartMirror:
            if (len != 1u) return core::RpcStatus::BadLen;
            next.uart_mirror = val[0];
            break;
        case core::ConfigKey::AuthRequired:
            if (len != 1u) return core::RpcStatus::BadLen;
            next.auth_required = val[0];
            break;
        case core::ConfigKey::RpcPort:
            if (len != 2u) return core::RpcStatus::BadLen;
            next.rpc_port = utils::rd16_le(val);
            break;
        case core::ConfigKey::StaTimeoutS:
            if (len != 2u) return core::RpcStatus::BadLen;
            next.sta_timeout_s = utils::rd16_le(val);
            break;
        case core::ConfigKey::BatteryLowMv:
            if (len != 2u) return core::RpcStatus::BadLen;
            next.battery_low_mv = utils::rd16_le(val);
            break;
        case core::ConfigKey::StaSsid:
            if (len > core::kCfgSsidMax) return core::RpcStatus::BadLen;
            std::memset(next.sta_ssid, 0, sizeof(next.sta_ssid));
            if (len != 0u) std::memcpy(next.sta_ssid, val, len);
            break;
        case core::ConfigKey::StaPsk:
            if (len > core::kCfgPskMax) return core::RpcStatus::BadLen;
            std::memset(next.sta_psk, 0, sizeof(next.sta_psk));
            if (len != 0u) std::memcpy(next.sta_psk, val, len);
            break;
        case core::ConfigKey::SoftApPsk:
            if (len > core::kCfgPskMax ||
                (len > 0u && len < 8u)) {
                return core::RpcStatus::BadLen;
            }
            std::memset(next.softap_psk, 0, sizeof(next.softap_psk));
            if (len != 0u) std::memcpy(next.softap_psk, val, len);
            break;
        case core::ConfigKey::DeviceId:
            if (len == 0u || len > core::kCfgDeviceIdMax) {
                return core::RpcStatus::BadLen;
            }
            std::memset(next.device_id, 0, sizeof(next.device_id));
            std::memcpy(next.device_id, val, len);
            break;
        case core::ConfigKey::AuthKey:
            if (!(len == 0u ||
                  (len >= 16u && len <= core::kCfgAuthKeyMax))) {
                return core::RpcStatus::BadLen;
            }
            std::memset(next.auth_key, 0, sizeof(next.auth_key));
            if (len != 0u) std::memcpy(next.auth_key, val, len);
            next.auth_key_len = static_cast<uint8_t>(len);
            break;
        default:
            return core::RpcStatus::BadArg;
    }

    if (validate(next) != core::RpcStatus::Ok) {
        return core::RpcStatus::BadArg;
    }
    cfg_ = next;
    return core::RpcStatus::Ok;
}

}  // namespace bk::services
