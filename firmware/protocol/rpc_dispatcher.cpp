#include "rpc_dispatcher.hpp"

#include <cstring>

#include "../config/app_config.hpp"
#include "../config/board_config.hpp"
#include "../config/storage_layout.hpp"
#include "../services/auth_service.hpp"
#include "../services/boot_guard.hpp"
#include "../services/camera_service.hpp"
#include "../services/config_service.hpp"
#include "../services/log_service.hpp"
#include "../services/ota_service.hpp"
#include "../utils/byte_order.hpp"
#include "../utils/crc.hpp"

namespace bk::protocol {
namespace {

/* Fixed static TX/chunk/staging buffers: never on a FreeRTOS task stack. */
uint8_t s_tx_frame[core::kRpcMaxFrameBytes];
uint8_t s_resp_buf[core::kRpcMaxPayload];
uint8_t s_chunk_pl[core::kRpcMaxPayload];
uint8_t s_chunk_data[core::kRpcMaxChunkBytes];
char s_path_buf[128];
core::SdFileEntry s_dir_entries[8];

inline constexpr size_t kSdListMax = 8u;
inline constexpr uint32_t kMemDumpMaxLen = 512u;

}  // namespace

void RpcDispatcher::init(const DispatcherDeps& deps) noexcept {
    deps_ = deps;
    pending_reboot_ = false;
    next_evt_seq_ = 1u;
    fallback_ms_ = 1000u;
}

void RpcDispatcher::init_session(RpcSession& session, const char* transport_name,
                                 bool is_network, RpcSendFn send,
                                 void* send_ctx) noexcept {
    session.transport_name = (transport_name != nullptr) ? transport_name
                                                         : "unknown";
    session.is_network = is_network;
    session.authed = false;
    session.last_auth_seq = 0u;
    session.session_nonce = 0u;
    session.send = send;
    session.send_ctx = send_ctx;
    if (deps_.auth != nullptr) {
        session.session_nonce = deps_.auth->generate_nonce();
    }
}

uint32_t RpcDispatcher::now_ms() noexcept {
    if (deps_.time != nullptr) {
        return deps_.time->now_ms();
    }
    return fallback_ms_++;
}

uint32_t RpcDispatcher::current_free_heap() noexcept {
    SysInfoExtra extra{};
    extra.free_heap = 128000u;
    if (deps_.system.sys_info != nullptr) {
        deps_.system.sys_info(deps_.system.ctx, extra);
    }
    return extra.free_heap;
}

bool RpcDispatcher::send_resp(RpcSession& session, uint16_t cmd,
                              core::RpcStatus status, uint32_t seq,
                              const uint8_t* payload,
                              uint16_t payload_len) noexcept {
    if (session.send == nullptr) {
        return false;
    }
    size_t flen = 0u;
    const core::RpcStatus rc = core::encode_frame(
        core::kRpcTypeResp, cmd, core::to_u16(status), seq, payload,
        payload_len, nullptr, 0u, 0u, s_tx_frame, sizeof(s_tx_frame), &flen);
    if (rc != core::RpcStatus::Ok) {
        return false;
    }
    return session.send(session.send_ctx, s_tx_frame, flen);
}

bool RpcDispatcher::send_event_frame(RpcSession& session, uint16_t evt,
                                     const uint8_t* payload,
                                     uint16_t payload_len) noexcept {
    if (session.send == nullptr) {
        return false;
    }
    size_t flen = 0u;
    const core::RpcStatus rc = core::encode_frame(
        core::kRpcTypeEvent, evt, 0u, next_evt_seq_++, payload, payload_len,
        nullptr, 0u, 0u, s_tx_frame, sizeof(s_tx_frame), &flen);
    if (rc != core::RpcStatus::Ok) {
        return false;
    }
    return session.send(session.send_ctx, s_tx_frame, flen);
}

bool RpcDispatcher::send_chunk_frame(RpcSession& session, uint16_t cmd,
                                     uint32_t seq, uint32_t stream_id,
                                     uint32_t total_len, uint32_t offset,
                                     uint8_t chunk_flags, const uint8_t* data,
                                     uint16_t data_len) noexcept {
    if (session.send == nullptr) {
        return false;
    }
    uint16_t pl_len = 0u;
    core::RpcStatus rc = core::encode_chunk_payload(
        stream_id, total_len, offset, chunk_flags, data, data_len, s_chunk_pl,
        sizeof(s_chunk_pl), &pl_len);
    if (rc != core::RpcStatus::Ok) {
        return false;
    }
    size_t flen = 0u;
    rc = core::encode_frame(core::kRpcTypeChunk, cmd, 0u, seq, s_chunk_pl,
                            pl_len, nullptr, 0u, 0u, s_tx_frame,
                            sizeof(s_tx_frame), &flen);
    if (rc != core::RpcStatus::Ok) {
        return false;
    }
    return session.send(session.send_ctx, s_tx_frame, flen);
}

bool RpcDispatcher::send_transfer_done(RpcSession& session,
                                       uint32_t stream_id, uint32_t sent,
                                       uint32_t crc,
                                       core::RpcStatus status) noexcept {
    uint8_t evt[16];
    utils::wr32_le(evt + 0, stream_id);
    utils::wr32_le(evt + 4, sent);
    utils::wr32_le(evt + 8, crc);
    utils::wr16_le(evt + 12, core::to_u16(status));
    utils::wr16_le(evt + 14, 0u);
    return send_event_frame(session, core::to_u16(core::RpcCmd::EvtTransferDone),
                            evt, static_cast<uint16_t>(sizeof(evt)));
}

bool RpcDispatcher::send_chunked_data(RpcSession& session, uint16_t cmd,
                                      uint32_t seq, uint32_t stream_id,
                                      const uint8_t* data,
                                      uint32_t len) noexcept {
    if (data == nullptr && len != 0u) {
        return false;
    }
    uint32_t crc = utils::kCrc32Init;
    uint32_t off = 0u;
    bool ok = true;
    while (off < len) {
        uint32_t take = len - off;
        if (take > core::kRpcMaxChunkBytes) {
            take = static_cast<uint32_t>(core::kRpcMaxChunkBytes);
        }
        uint8_t flags = 0u;
        if (off == 0u) {
            flags |= core::kRpcChunkFlagSof;
        }
        if (off + take >= len) {
            flags |= core::kRpcChunkFlagEof;
        }
        crc = utils::crc32_update(crc, data + off, take);
        if (!send_chunk_frame(session, cmd, seq, stream_id, len, off, flags,
                              data + off, static_cast<uint16_t>(take))) {
            ok = false;
            break;
        }
        off += take;
    }
    const uint32_t final_crc = utils::crc32_finalize(crc);
    (void)send_transfer_done(session, stream_id, ok ? len : off, final_crc,
                             ok ? core::RpcStatus::Ok : core::RpcStatus::Fs);
    return ok;
}

bool RpcDispatcher::emit_event(RpcSession& session, core::RpcCmd evt,
                               const uint8_t* payload, size_t len) noexcept {
    if (len > core::kRpcMaxPayload ||
        (len != 0u && payload == nullptr)) {
        return false;
    }
    return send_event_frame(session, core::to_u16(evt), payload,
                            static_cast<uint16_t>(len));
}

bool RpcDispatcher::take_pending_reboot() noexcept {
    if (pending_reboot_) {
        pending_reboot_ = false;
        return true;
    }
    return false;
}

bool RpcDispatcher::is_public_cmd(uint16_t cmd) noexcept {
    switch (cmd) {
        case core::to_u16(core::RpcCmd::Ping):
        case core::to_u16(core::RpcCmd::SysInfo):
        case core::to_u16(core::RpcCmd::GetNonce):
        case core::to_u16(core::RpcCmd::AuthLogin):
            return true;
        default:
            return false;
    }
}

bool RpcDispatcher::range_allowed(uint32_t addr, uint32_t len) noexcept {
    if (len == 0u || (addr & 3u) != 0u) {
        return false;
    }
    const auto in_window = [addr, len](uint32_t base, uint32_t end) {
        return addr >= base && addr < end && len <= (end - addr);
    };
    return in_window(0x00800000u, 0x00804000u) ||
           in_window(0x00809000u, 0x00809400u) ||
           in_window(0x00A03000u, 0x00A04200u);
}

void RpcDispatcher::dispatch_frame(RpcSession& session,
                                   const uint8_t* raw_frame,
                                   const core::FrameView& view) noexcept {
    if (raw_frame == nullptr || session.send == nullptr) {
        return;
    }
    if (view.type != core::kRpcTypeReq && view.type != core::kRpcTypeChunk) {
        return;
    }

    const uint16_t cmd = view.cmd;

    /* Authentication gate: public commands bypass per-frame HMAC checks;
     * protected commands require HMAC-SHA256 auth_tag when auth_required is
     * set in config (and always verify optional tags when a key exists). */
    if (!is_public_cmd(cmd) && deps_.auth != nullptr) {
        bool auth_required = false;
        if (deps_.config != nullptr) {
            const core::DeviceConfig& cfg = deps_.config->config();
            auth_required =
                (cfg.auth_required != 0u && cfg.auth_key_len >= 16u);
        }
        const bool has_tag = (view.flags & core::kRpcFlagAuth) != 0u &&
                             view.auth_tag != nullptr;
        if (!(auth_required && session.authed && !has_tag)) {
            const core::RpcStatus rc =
                deps_.auth->verify_frame(raw_frame, view, auth_required);
            if (rc != core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
                return;
            }
        }
        session.authed = deps_.auth->is_authenticated();
        session.last_auth_seq = deps_.auth->last_auth_seq();
        session.session_nonce = deps_.auth->session_nonce();
    }

    /* Dangerous command acknowledgement gate. */
    if (services::AuthService::is_dangerous_cmd(cmd) &&
        (view.flags & core::kRpcFlagDangerousAck) == 0u) {
        (void)send_resp(session, cmd, core::RpcStatus::ForbiddenDangerous,
                        view.seq, nullptr, 0u);
        return;
    }

    if (cmd <= 0x00FFu) {
        handle_system(session, raw_frame, view);
    } else if (cmd >= 0x0100u && cmd <= 0x01FFu) {
        handle_auth_cfg(session, raw_frame, view);
    } else if (cmd >= 0x0200u && cmd <= 0x02FFu) {
        handle_ota(session, view);
    } else if (cmd >= 0x0300u && cmd <= 0x03FFu) {
        handle_peripheral(session, view);
    } else if (cmd >= 0x0400u && cmd <= 0x04FFu) {
        handle_camera(session, view);
    } else if (cmd >= 0x0500u && cmd <= 0x05FFu) {
        handle_storage(session, view);
    } else {
        (void)send_resp(session, cmd, core::RpcStatus::Unsupported, view.seq,
                        nullptr, 0u);
    }
}

void RpcDispatcher::handle_system(RpcSession& session,
                                  const uint8_t* raw_frame,
                                  const core::FrameView& view) noexcept {
    (void)raw_frame;
    const uint16_t cmd = view.cmd;
    uint8_t* out = s_resp_buf;

    switch (static_cast<core::RpcCmd>(cmd)) {
        case core::RpcCmd::Ping: {
            uint8_t resp[4];
            utils::wr32_le(resp, now_ms());
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, resp,
                            4u);
            break;
        }

        case core::RpcCmd::SysInfo: {
            std::memset(out, 0, 76u);
            const char* ver = config::kFirmwareVersion;
            size_t vn = std::strlen(ver);
            if (vn > 23u) vn = 23u;
            std::memcpy(out, ver, vn);
            utils::wr32_le(out + 24, now_ms());
            const core::BootState* bs =
                deps_.boot_guard ? &deps_.boot_guard->state() : nullptr;
            const uint32_t reset_reason = bs ? bs->last_reset_reason : 0u;
            const uint16_t fail_cnt = bs ? bs->fail_cnt : 0u;
            const uint8_t safe_mode =
                (deps_.boot_guard && deps_.boot_guard->is_safe_mode()) ? 1u
                                                                      : 0u;
            const uint8_t ota_state =
                bs ? static_cast<uint8_t>(bs->ota_state) : 0u;
            const uint32_t safe_flags = bs ? bs->safe_mode_flags : 0u;
            utils::wr32_le(out + 28, reset_reason);
            utils::wr16_le(out + 32, fail_cnt);
            out[34] = safe_mode;
            out[35] = ota_state;

            SysInfoExtra extra{};
            extra.free_heap = 128000u;
            if (deps_.system.sys_info != nullptr) {
                deps_.system.sys_info(deps_.system.ctx, extra);
            }
            out[36] = extra.wifi_mode;
            out[37] = extra.connected;
            out[38] = static_cast<uint8_t>(extra.rssi);
            out[39] = deps_.config
                          ? deps_.config->config().auth_required
                          : 0u;
            std::memcpy(out + 40, extra.ip, 16u);
            std::memcpy(out + 56, extra.mac, 6u);
            const uint16_t port = deps_.config
                                      ? deps_.config->config().rpc_port
                                      : config::kDefaultTcpPort;
            utils::wr16_le(out + 62, port);
            utils::wr32_le(out + 64, safe_flags);
            utils::wr32_le(out + 68, extra.free_heap);
            utils::wr32_le(out + 72, config::kOtaDlSize);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            76u);
            break;
        }

        case core::RpcCmd::Stats: {
            std::memset(out, 0, 24u);
            const core::BootState* bs =
                deps_.boot_guard ? &deps_.boot_guard->state() : nullptr;
            utils::wr32_le(out + 0, now_ms());
            utils::wr32_le(out + 4, bs ? bs->last_reset_reason : 0u);
            utils::wr32_le(out + 8, current_free_heap());
            utils::wr32_le(out + 12, deps_.log
                                         ? static_cast<uint32_t>(
                                               deps_.log->used())
                                         : 0u);
            utils::wr32_le(out + 16, deps_.log ? deps_.log->dropped() : 0u);
            utils::wr16_le(out + 20, bs ? bs->fail_cnt : 0u);
            utils::wr16_le(out + 22,
                           (deps_.boot_guard &&
                            deps_.boot_guard->is_safe_mode())
                               ? 1u
                               : 0u);
            if (deps_.system.stats != nullptr) {
                deps_.system.stats(deps_.system.ctx, out);
            }
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            24u);
            break;
        }

        case core::RpcCmd::LogSetLevel: {
            if (view.payload_len != 1u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            if (view.payload[0] > core::kLogLevelMax) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            if (deps_.log != nullptr) {
                deps_.log->set_level(
                    static_cast<core::LogLevel>(view.payload[0]));
            }
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq,
                            nullptr, 0u);
            break;
        }

        case core::RpcCmd::LogPull: {
            uint32_t req_off = 0u;
            uint32_t req_max = static_cast<uint32_t>(config::kLogRingSize);
            if (view.payload_len >= 4u) {
                req_off = utils::rd32_le(view.payload);
            }
            if (view.payload_len >= 8u) {
                const uint32_t m = utils::rd32_le(view.payload + 4);
                if (m > 0u && m < req_max) {
                    req_max = m;
                }
            }
            const uint32_t total =
                deps_.log ? static_cast<uint32_t>(deps_.log->used()) : 0u;
            if (req_off > total) {
                req_off = total;
            }
            uint32_t avail = total - req_off;
            if (avail > req_max) {
                avail = req_max;
            }
            const uint32_t stream_id = now_ms() ^ (view.seq << 8);
            uint8_t hdr[12];
            utils::wr32_le(hdr + 0, stream_id);
            utils::wr32_le(hdr + 4, avail);
            utils::wr32_le(hdr + 8, req_off);
            if (!send_resp(session, cmd, core::RpcStatus::Ok, view.seq, hdr,
                           static_cast<uint16_t>(sizeof(hdr)))) {
                break;
            }
            uint32_t sent = 0u;
            uint32_t crc = utils::kCrc32Init;
            while (sent < avail) {
                uint32_t take = avail - sent;
                if (take > core::kRpcMaxChunkBytes) {
                    take = static_cast<uint32_t>(core::kRpcMaxChunkBytes);
                }
                const size_t got =
                    deps_.log
                        ? deps_.log->read_slice(req_off + sent, s_chunk_data,
                                                take, nullptr)
                        : 0u;
                if (got == 0u) {
                    break;
                }
                uint8_t flags = 0u;
                if (sent == 0u) flags |= core::kRpcChunkFlagSof;
                if (sent + got >= avail) flags |= core::kRpcChunkFlagEof;
                crc = utils::crc32_update(crc, s_chunk_data, got);
                if (!send_chunk_frame(session, cmd, view.seq, stream_id, avail,
                                      sent, flags, s_chunk_data,
                                      static_cast<uint16_t>(got))) {
                    break;
                }
                sent += static_cast<uint32_t>(got);
            }
            (void)send_transfer_done(session, stream_id, sent,
                                     utils::crc32_finalize(crc),
                                     core::RpcStatus::Ok);
            break;
        }

        case core::RpcCmd::CrashGet: {
            core::CrashRecord rec{};
            const bool has =
                deps_.system.crash_get != nullptr &&
                deps_.system.crash_get(deps_.system.ctx, rec);
            if (!has) {
                (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq,
                                nullptr, 0u);
            } else {
                (void)send_resp(
                    session, cmd, core::RpcStatus::Ok, view.seq,
                    reinterpret_cast<const uint8_t*>(&rec),
                    static_cast<uint16_t>(sizeof(rec)));
            }
            break;
        }

        case core::RpcCmd::CrashClear: {
            const bool ok =
                deps_.system.crash_clear == nullptr ||
                deps_.system.crash_clear(deps_.system.ctx);
            (void)send_resp(session, cmd,
                            ok ? core::RpcStatus::Ok : core::RpcStatus::Fs,
                            view.seq, nullptr, 0u);
            break;
        }

        case core::RpcCmd::MemPeek: {
            if (view.payload_len != 4u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint32_t addr = utils::rd32_le(view.payload);
            if (!range_allowed(addr, 4u)) {
                (void)send_resp(session, cmd,
                                core::RpcStatus::AddrNotAllowed, view.seq,
                                nullptr, 0u);
                break;
            }
            uint32_t value = 0u;
            bool ok = true;
            if (deps_.system.mem_peek != nullptr) {
                ok = deps_.system.mem_peek(deps_.system.ctx, addr, value);
            } else {
                value = addr ^ 0xA5A55A5Au;
            }
            if (!ok) {
                (void)send_resp(session, cmd, core::RpcStatus::Fs, view.seq,
                                nullptr, 0u);
                break;
            }
            uint8_t resp[8];
            utils::wr32_le(resp + 0, addr);
            utils::wr32_le(resp + 4, value);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, resp,
                            8u);
            break;
        }

        case core::RpcCmd::MemPoke: {
            if (view.payload_len != 8u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint32_t addr = utils::rd32_le(view.payload);
            const uint32_t value = utils::rd32_le(view.payload + 4);
            if (!range_allowed(addr, 4u)) {
                (void)send_resp(session, cmd,
                                core::RpcStatus::AddrNotAllowed, view.seq,
                                nullptr, 0u);
                break;
            }
            const bool ok =
                deps_.system.mem_poke == nullptr ||
                deps_.system.mem_poke(deps_.system.ctx, addr, value);
            (void)send_resp(session, cmd,
                            ok ? core::RpcStatus::Ok : core::RpcStatus::Fs,
                            view.seq, nullptr, 0u);
            break;
        }

        case core::RpcCmd::MemDump: {
            if (view.payload_len != 8u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint32_t addr = utils::rd32_le(view.payload);
            const uint32_t len = utils::rd32_le(view.payload + 4);
            if (len == 0u || len > kMemDumpMaxLen) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            if (!range_allowed(addr, len)) {
                (void)send_resp(session, cmd,
                                core::RpcStatus::AddrNotAllowed, view.seq,
                                nullptr, 0u);
                break;
            }
            bool ok = true;
            if (deps_.system.mem_dump != nullptr) {
                ok = deps_.system.mem_dump(deps_.system.ctx, addr,
                                           s_chunk_data, len);
            } else {
                uint32_t off = 0u;
                while (off < len) {
                    const uint32_t word_addr = addr + off;
                    uint32_t word = 0u;
                    if (deps_.system.mem_peek != nullptr) {
                        if (!deps_.system.mem_peek(deps_.system.ctx,
                                                   word_addr, word)) {
                            ok = false;
                            break;
                        }
                    } else {
                        word = word_addr ^ 0xA5A55A5Au;
                    }
                    uint8_t wb[4];
                    utils::wr32_le(wb, word);
                    uint32_t n = len - off;
                    if (n > 4u) n = 4u;
                    std::memcpy(s_chunk_data + off, wb, n);
                    off += n;
                }
            }
            if (!ok) {
                (void)send_resp(session, cmd, core::RpcStatus::Fs, view.seq,
                                nullptr, 0u);
                break;
            }
            const uint32_t stream_id = now_ms() ^ (view.seq << 8);
            uint8_t hdr[12];
            utils::wr32_le(hdr + 0, stream_id);
            utils::wr32_le(hdr + 4, len);
            utils::wr32_le(hdr + 8, addr);
            if (!send_resp(session, cmd, core::RpcStatus::Ok, view.seq, hdr,
                           static_cast<uint16_t>(sizeof(hdr)))) {
                break;
            }
            (void)send_chunked_data(session, cmd, view.seq, stream_id,
                                    s_chunk_data, len);
            break;
        }

        case core::RpcCmd::SelfTestRun: {
            uint8_t resp[4];
            utils::wr32_le(resp, 0u);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, resp,
                            4u);
            break;
        }

        case core::RpcCmd::SafeModeSet: {
            if (view.payload_len != 1u || view.payload[0] > 2u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint8_t action = view.payload[0];
            if (action != 2u) {
                if (deps_.system.safe_mode_set != nullptr) {
                    (void)deps_.system.safe_mode_set(deps_.system.ctx, action);
                } else if (deps_.boot_guard != nullptr) {
                    if (action == 1u) {
                        deps_.boot_guard->enter_safe_mode(core::kSafeFlagManual);
                    } else {
                        deps_.boot_guard->exit_safe_mode();
                    }
                }
            }
            const bool sm =
                (deps_.boot_guard != nullptr && deps_.boot_guard->is_safe_mode());
            const uint32_t sf =
                (deps_.boot_guard != nullptr)
                    ? deps_.boot_guard->state().safe_mode_flags
                    : 0u;
            uint8_t resp[5];
            resp[0] = sm ? 1u : 0u;
            utils::wr32_le(resp + 1, sf);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, resp,
                            5u);
            break;
        }

        case core::RpcCmd::Reboot: {
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq,
                            nullptr, 0u);
            pending_reboot_ = true;
            if (deps_.system.reboot != nullptr) {
                deps_.system.reboot(deps_.system.ctx);
            }
            break;
        }

        case core::RpcCmd::FactoryReset: {
            const bool ok =
                deps_.system.factory_reset == nullptr ||
                deps_.system.factory_reset(deps_.system.ctx);
            if (!ok) {
                (void)send_resp(session, cmd, core::RpcStatus::Fs, view.seq,
                                nullptr, 0u);
                break;
            }
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq,
                            nullptr, 0u);
            pending_reboot_ = true;
            break;
        }

        default:
            (void)send_resp(session, cmd, core::RpcStatus::Unsupported,
                            view.seq, nullptr, 0u);
            break;
    }
}

void RpcDispatcher::handle_auth_cfg(RpcSession& session,
                                    const uint8_t* raw_frame,
                                    const core::FrameView& view) noexcept {
    const uint16_t cmd = view.cmd;
    uint8_t* out = s_resp_buf;

    switch (static_cast<core::RpcCmd>(cmd)) {
        case core::RpcCmd::GetNonce: {
            const uint32_t nonce =
                deps_.auth ? deps_.auth->generate_nonce() : 0u;
            session.session_nonce = nonce;
            session.last_auth_seq = 0u;
            session.authed = false;
            uint8_t resp[4];
            utils::wr32_le(resp, nonce);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, resp,
                            4u);
            break;
        }

        case core::RpcCmd::AuthLogin: {
            core::RpcStatus rc = core::RpcStatus::Unsupported;
            if (deps_.auth != nullptr) {
                rc = deps_.auth->login(raw_frame, view);
                if (rc == core::RpcStatus::Ok) {
                    session.authed = deps_.auth->is_authenticated();
                    session.last_auth_seq = deps_.auth->last_auth_seq();
                    session.session_nonce = deps_.auth->session_nonce();
                }
            }
            (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
            break;
        }

        case core::RpcCmd::CfgGet: {
            if (view.payload_len < 1u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            if (deps_.config == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint8_t key = view.payload[0];
            out[0] = key;
            size_t olen = 0u;
            const core::RpcStatus rc = deps_.config->get_param(
                static_cast<core::ConfigKey>(key), out + 1,
                core::kRpcMaxPayload - 1u, olen);
            if (rc != core::RpcStatus::Ok) {
                const core::RpcStatus st =
                    (rc == core::RpcStatus::AuthFail)
                        ? core::RpcStatus::AuthFail
                        : core::RpcStatus::BadArg;
                (void)send_resp(session, cmd, st, view.seq, nullptr, 0u);
                break;
            }
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            static_cast<uint16_t>(1u + olen));
            break;
        }

        case core::RpcCmd::CfgSet: {
            if (view.payload_len < 1u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            if (deps_.config == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint8_t key = view.payload[0];
            const core::RpcStatus rc = deps_.config->set_param(
                static_cast<core::ConfigKey>(key), view.payload + 1,
                static_cast<size_t>(view.payload_len - 1u));
            if (rc != core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            const core::DeviceConfig& cfg = deps_.config->config();
            if (key == static_cast<uint8_t>(core::ConfigKey::LogLevel) &&
                deps_.log != nullptr) {
                deps_.log->set_level(
                    static_cast<core::LogLevel>(cfg.log_level));
            }
            if (key == static_cast<uint8_t>(core::ConfigKey::UartMirror) &&
                deps_.log != nullptr) {
                deps_.log->set_uart_mirror(cfg.uart_mirror != 0u);
            }
            if (key == static_cast<uint8_t>(core::ConfigKey::AuthKey) &&
                deps_.auth != nullptr) {
                deps_.auth->init(cfg.auth_key, cfg.auth_key_len, deps_.time);
                const uint32_t nonce = deps_.auth->generate_nonce();
                session.session_nonce = nonce;
                session.last_auth_seq = 0u;
                session.authed = false;
            }
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq,
                            nullptr, 0u);
            break;
        }

        case core::RpcCmd::CfgSave: {
            if (deps_.config == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            const core::RpcStatus rc = deps_.config->save();
            (void)send_resp(
                session, cmd,
                rc == core::RpcStatus::Ok ? core::RpcStatus::Ok
                                          : core::RpcStatus::Fs,
                view.seq, nullptr, 0u);
            break;
        }

        default:
            (void)send_resp(session, cmd, core::RpcStatus::Unsupported,
                            view.seq, nullptr, 0u);
            break;
    }
}

void RpcDispatcher::handle_ota(RpcSession& session,
                               const core::FrameView& view) noexcept {
    const uint16_t cmd = view.cmd;
    uint8_t* out = s_resp_buf;

    switch (static_cast<core::RpcCmd>(cmd)) {
        case core::RpcCmd::OtaBegin: {
            if (view.payload_len < 4u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            if (deps_.ota == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint32_t total_len = utils::rd32_le(view.payload);
            const uint8_t* sha =
                (view.payload_len >= 36u) ? (view.payload + 4) : nullptr;
            const core::RpcStatus rc = deps_.ota->begin(total_len, sha);
            if (rc == core::RpcStatus::Ok && deps_.system.set_power_save != nullptr) {
                deps_.system.set_power_save(deps_.system.ctx, false);
            }
            utils::wr32_le(out + 0, total_len);
            utils::wr32_le(out + 4, config::kOtaDlSize);
            (void)send_resp(session, cmd, rc, view.seq, out, 8u);
            break;
        }

        case core::RpcCmd::OtaChunk: {
            if (deps_.ota == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            core::ChunkView cv{};
            core::RpcStatus rc = core::decode_chunk_payload(
                view.payload, view.payload_len, &cv);
            if (rc != core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
                break;
            }
            rc = deps_.ota->write_chunk(cv.offset, cv.data, cv.chunk_len);
            const core::OtaStatus& st = deps_.ota->status();
            utils::wr32_le(out + 0, cv.offset);
            utils::wr32_le(out + 4, st.bytes_written);
            (void)send_resp(session, cmd, rc, view.seq, out, 8u);
            break;
        }

        case core::RpcCmd::OtaCommit: {
            if (deps_.ota == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            char ver[24];
            std::memset(ver, 0, sizeof(ver));
            const core::RpcStatus rc = deps_.ota->commit(ver);
            if (rc == core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq,
                                reinterpret_cast<const uint8_t*>(ver), 24u);
                pending_reboot_ = true;
            } else {
                if (deps_.system.set_power_save != nullptr) {
                    deps_.system.set_power_save(deps_.system.ctx, true);
                }
                utils::wr32_le(out, deps_.ota->status().last_err);
                (void)send_resp(session, cmd, rc, view.seq, out, 4u);
            }
            break;
        }

        case core::RpcCmd::OtaAbort: {
            const core::RpcStatus rc =
                deps_.ota ? deps_.ota->abort() : core::RpcStatus::BadArg;
            if (deps_.system.set_power_save != nullptr) {
                deps_.system.set_power_save(deps_.system.ctx, true);
            }
            (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
            break;
        }

        case core::RpcCmd::OtaStatus: {
            std::memset(out, 0, 44u);
            core::OtaStatus st{};
            if (deps_.ota != nullptr) {
                deps_.ota->get_status(st);
            }
            const core::BootState* bs =
                deps_.boot_guard ? &deps_.boot_guard->state() : nullptr;
            out[0] = static_cast<uint8_t>(st.state);
            out[1] = bs ? static_cast<uint8_t>(bs->ota_state) : 0u;
            out[2] = (deps_.boot_guard && deps_.boot_guard->is_safe_mode())
                         ? 1u
                         : 0u;
            out[3] = 0u;
            utils::wr32_le(out + 4, st.total_len);
            utils::wr32_le(out + 8, st.bytes_written);
            utils::wr32_le(out + 12, st.last_err);
            utils::wr32_le(out + 16, config::kOtaDlSize);
            const char* vs =
                (bs != nullptr && bs->pending_ver[0] != '\0')
                    ? bs->pending_ver
                    : config::kFirmwareVersion;
            size_t vn = std::strlen(vs);
            if (vn > 23u) vn = 23u;
            std::memcpy(out + 20, vs, vn);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            44u);
            break;
        }

        case core::RpcCmd::OtaFromSd: {
            if (deps_.ota == nullptr || deps_.storage == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::NoCard,
                                view.seq, nullptr, 0u);
                break;
            }
            if (view.payload_len == 0u) {
                const size_t n = std::strlen(config::kOtaUpdatePath);
                if (n >= sizeof(s_path_buf)) {
                    (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                    view.seq, nullptr, 0u);
                    break;
                }
                std::memcpy(s_path_buf, config::kOtaUpdatePath, n + 1u);
            } else if (view.payload_len >= sizeof(s_path_buf)) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            } else {
                std::memcpy(s_path_buf, view.payload, view.payload_len);
                s_path_buf[view.payload_len] = '\0';
            }
            char ver[24];
            std::memset(ver, 0, sizeof(ver));
            const core::RpcStatus rc = deps_.ota->install_from_storage(
                *deps_.storage, s_path_buf, ver);
            if (rc == core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq,
                                reinterpret_cast<const uint8_t*>(ver), 24u);
                pending_reboot_ = true;
            } else {
                if (deps_.system.set_power_save != nullptr) {
                    deps_.system.set_power_save(deps_.system.ctx, true);
                }
                utils::wr32_le(out, deps_.ota->status().last_err);
                (void)send_resp(session, cmd, rc, view.seq, out, 4u);
            }
            break;
        }

        default:
            (void)send_resp(session, cmd, core::RpcStatus::Unsupported,
                            view.seq, nullptr, 0u);
            break;
    }
}

void RpcDispatcher::handle_peripheral(RpcSession& session,
                                      const core::FrameView& view) noexcept {
    const uint16_t cmd = view.cmd;
    uint8_t* out = s_resp_buf;

    switch (static_cast<core::RpcCmd>(cmd)) {
        case core::RpcCmd::GpioGet: {
            if (view.payload_len != 1u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint8_t pin = view.payload[0];
            if (pin >= 40u || deps_.gpio == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            uint8_t resp[2];
            resp[0] = pin;
            resp[1] = deps_.gpio->read_pin(pin) ? 1u : 0u;
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, resp,
                            2u);
            break;
        }

        case core::RpcCmd::GpioSet: {
            if (view.payload_len != 2u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint8_t pin = view.payload[0];
            const uint8_t level = view.payload[1];
            if (pin >= 40u || level > 1u || deps_.gpio == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            deps_.gpio->write_pin(pin, level != 0u);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq,
                            nullptr, 0u);
            break;
        }

        case core::RpcCmd::AdcRead: {
            if (view.payload_len > 1u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint8_t channel =
                (view.payload_len == 1u) ? view.payload[0]
                                         : config::kAdcBatteryChannel;
            if (channel > 15u || deps_.adc == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            core::BatteryReading reading{};
            if (!deps_.adc->read(channel, reading) || reading.valid == 0u) {
                (void)send_resp(session, cmd, core::RpcStatus::Timeout,
                                view.seq, nullptr, 0u);
                break;
            }
            utils::wr16_le(out + 0, reading.millivolts);
            utils::wr16_le(out + 2, reading.raw);
            out[4] = channel;
            out[5] = reading.valid;
            utils::wr16_le(out + 6, 0u);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            8u);
            break;
        }

        case core::RpcCmd::I2cScan: {
            if (deps_.i2c == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            uint8_t count = 0u;
            for (uint16_t addr = 0x08u; addr <= 0x77u; ++addr) {
                if (deps_.i2c->probe(static_cast<uint8_t>(addr)) &&
                    count < (core::kRpcMaxPayload - 1u)) {
                    out[1u + count] = static_cast<uint8_t>(addr);
                    ++count;
                }
            }
            out[0] = count;
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            static_cast<uint16_t>(1u + count));
            break;
        }

        case core::RpcCmd::I2cRegRead: {
            if (view.payload_len != 2u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint8_t addr7 = view.payload[0];
            const uint8_t reg = view.payload[1];
            if (addr7 > 0x7Fu || deps_.i2c == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            uint8_t value = 0u;
            if (!deps_.i2c->read_reg(addr7, reg, &value)) {
                (void)send_resp(session, cmd, core::RpcStatus::I2cNack,
                                view.seq, nullptr, 0u);
                break;
            }
            out[0] = addr7;
            out[1] = reg;
            out[2] = value;
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            3u);
            break;
        }

        case core::RpcCmd::I2cRegWrite: {
            if (view.payload_len != 3u) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint8_t addr7 = view.payload[0];
            const uint8_t reg = view.payload[1];
            const uint8_t value = view.payload[2];
            if (addr7 > 0x7Fu || deps_.i2c == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            if (!deps_.i2c->write_reg(addr7, reg, value)) {
                (void)send_resp(session, cmd, core::RpcStatus::I2cNack,
                                view.seq, nullptr, 0u);
                break;
            }
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq,
                            nullptr, 0u);
            break;
        }

        default:
            (void)send_resp(session, cmd, core::RpcStatus::Unsupported,
                            view.seq, nullptr, 0u);
            break;
    }
}

void RpcDispatcher::handle_camera(RpcSession& session,
                                  const core::FrameView& view) noexcept {
    const uint16_t cmd = view.cmd;
    uint8_t* out = s_resp_buf;

    switch (static_cast<core::RpcCmd>(cmd)) {
        case core::RpcCmd::CamInfo: {
            if (deps_.camera == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            core::CameraInfo info{};
            const core::RpcStatus rc = deps_.camera->probe(info);
            if (rc != core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
                break;
            }
            utils::wr16_le(out + 0, info.chip_id);
            out[2] = info.i2c_addr;
            out[3] = info.detected;
            utils::wr16_le(out + 4, info.width);
            utils::wr16_le(out + 6, info.height);
            out[8] = info.format;
            out[9] = 0u;
            out[10] = 0u;
            out[11] = 0u;
            utils::wr32_le(out + 12, info.max_frame_bytes);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            16u);
            break;
        }

        case core::RpcCmd::CamSetParam: {
            if (deps_.camera == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            core::CameraParam param{};
            if (view.payload_len == 6u) {
                const uint16_t w = utils::rd16_le(view.payload + 0);
                const uint16_t h = utils::rd16_le(view.payload + 2);
                const uint16_t q = utils::rd16_le(view.payload + 4);
                if (w == 0u || w > 4096u || h == 0u || h > 4096u ||
                    q > 100u) {
                    (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                    view.seq, nullptr, 0u);
                    break;
                }
                param.width = w;
                param.height = h;
                param.quality = static_cast<uint8_t>(q);
            } else if (view.payload_len == 8u) {
                /* Legacy 8-byte camera parameter payload. */
                std::memcpy(&param, view.payload, 8u);
            } else if (view.payload_len ==
                       static_cast<uint16_t>(sizeof(core::CameraParam))) {
                std::memcpy(&param, view.payload,
                            sizeof(core::CameraParam));
            } else {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const core::RpcStatus rc = deps_.camera->set_param(param);
            (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
            break;
        }

        case core::RpcCmd::CamCapture: {
            if (deps_.camera == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint8_t* data = nullptr;
            uint32_t len = 0u;
            core::CaptureMeta meta{};
            const core::RpcStatus rc =
                deps_.camera->capture(data, len, &meta);
            if (rc != core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
                break;
            }
            if (data == nullptr || len == 0u) {
                (void)send_resp(session, cmd, core::RpcStatus::CamCapture,
                                view.seq, nullptr, 0u);
                break;
            }
            const uint32_t stream_id = now_ms() ^ (view.seq << 8);
            utils::wr32_le(out + 0, stream_id);
            utils::wr32_le(out + 4, len);
            utils::wr32_le(out + 8, meta.width);
            utils::wr32_le(out + 12, meta.height);
            utils::wr32_le(out + 16, meta.format);
            utils::wr32_le(out + 20, meta.timestamp_ms);
            utils::wr32_le(out + 24, meta.crc32);
            if (!send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                           28u)) {
                break;
            }
            (void)send_chunked_data(session, cmd, view.seq, stream_id, data,
                                    len);
            break;
        }

        case core::RpcCmd::CamBusReset: {
            if (deps_.camera == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            const core::RpcStatus rc = deps_.camera->bus_reset();
            (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
            break;
        }

        case core::RpcCmd::CamStreamStart: {
            if (deps_.system.cam_stream_start == nullptr ||
                (view.payload_len != 0u && view.payload_len != 4u)) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            uint16_t interval_ms = 0u;
            uint16_t ttl_sec = 30u;
            if (view.payload_len == 4u) {
                interval_ms = utils::rd16_le(view.payload + 0);
                ttl_sec = utils::rd16_le(view.payload + 2);
            }
            uint32_t sid = 0u;
            uint16_t udp_port = 0u;
            if (!deps_.system.cam_stream_start(deps_.system.ctx, interval_ms,
                                               ttl_sec, sid, udp_port)) {
                (void)send_resp(session, cmd, core::RpcStatus::Unsupported,
                                view.seq, nullptr, 0u);
                break;
            }
            uint8_t out[8]{};
            utils::wr32_le(out + 0, sid);
            utils::wr16_le(out + 4, udp_port);
            utils::wr16_le(out + 6, 0u);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            8u);
            break;
        }

        case core::RpcCmd::CamStreamStop: {
            if (deps_.system.cam_stream_stop != nullptr) {
                deps_.system.cam_stream_stop(deps_.system.ctx);
            }
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq,
                            nullptr, 0u);
            break;
        }

        default:
            (void)send_resp(session, cmd, core::RpcStatus::Unsupported,
                            view.seq, nullptr, 0u);
            break;
    }
}

void RpcDispatcher::handle_storage(RpcSession& session,
                                   const core::FrameView& view) noexcept {
    const uint16_t cmd = view.cmd;
    uint8_t* out = s_resp_buf;

    switch (static_cast<core::RpcCmd>(cmd)) {
        case core::RpcCmd::SdInfo: {
            if (deps_.storage == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::NoCard,
                                view.seq, nullptr, 0u);
                break;
            }
            core::SdInfo info{};
            const core::RpcStatus rc = deps_.storage->info(info);
            if (rc != core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
                break;
            }
            out[0] = info.mounted;
            out[1] = info.card_type;
            utils::wr16_le(out + 2, info.reserved);
            utils::wr32_le(out + 4, info.capacity_bytes);
            utils::wr32_le(out + 8, info.free_bytes);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            12u);
            break;
        }

        case core::RpcCmd::SdList: {
            if (deps_.storage == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::NoCard,
                                view.seq, nullptr, 0u);
                break;
            }
            if (view.payload_len >= sizeof(s_path_buf)) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            if (view.payload_len == 0u) {
                s_path_buf[0] = '/';
                s_path_buf[1] = '\0';
            } else {
                std::memcpy(s_path_buf, view.payload, view.payload_len);
                s_path_buf[view.payload_len] = '\0';
            }
            size_t count = 0u;
            const core::RpcStatus rc = deps_.storage->list(
                s_path_buf, s_dir_entries, kSdListMax, count);
            if (rc != core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
                break;
            }
            if (count > kSdListMax) {
                count = kSdListMax;
            }
            utils::wr16_le(out + 0, static_cast<uint16_t>(count));
            size_t pos = 2u;
            for (size_t i = 0; i < count; ++i) {
                if (pos + 72u > core::kRpcMaxPayload) {
                    break;
                }
                uint8_t* rec = out + pos;
                std::memset(rec, 0, 72u);
                size_t nl = 0u;
                while (nl < 63u && s_dir_entries[i].name[nl] != '\0') {
                    ++nl;
                }
                std::memcpy(rec, s_dir_entries[i].name, nl);
                utils::wr32_le(rec + 64, s_dir_entries[i].size);
                rec[68] = s_dir_entries[i].is_dir;
                pos += 72u;
            }
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            static_cast<uint16_t>(pos));
            break;
        }

        case core::RpcCmd::SdReadFile: {
            if (deps_.storage == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::NoCard,
                                view.seq, nullptr, 0u);
                break;
            }
            if (view.payload_len == 0u ||
                view.payload_len >= sizeof(s_path_buf)) {
                (void)send_resp(session, cmd,
                                view.payload_len == 0u
                                    ? core::RpcStatus::BadArg
                                    : core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            std::memcpy(s_path_buf, view.payload, view.payload_len);
            s_path_buf[view.payload_len] = '\0';
            if (!deps_.storage->is_mounted()) {
                (void)send_resp(session, cmd, core::RpcStatus::NoCard,
                                view.seq, nullptr, 0u);
                break;
            }
            uint32_t total = 0u;
            core::RpcStatus rc = deps_.storage->file_size(s_path_buf, total);
            if (rc != core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
                break;
            }
            const uint32_t stream_id = now_ms() ^ (view.seq << 8);
            uint8_t hdr[12];
            utils::wr32_le(hdr + 0, stream_id);
            utils::wr32_le(hdr + 4, total);
            utils::wr32_le(hdr + 8, 0u);
            if (!send_resp(session, cmd, core::RpcStatus::Ok, view.seq, hdr,
                           static_cast<uint16_t>(sizeof(hdr)))) {
                break;
            }
            uint32_t offset = 0u;
            uint32_t crc = utils::kCrc32Init;
            bool ok = true;
            core::RpcStatus read_rc = core::RpcStatus::Ok;
            while (offset < total) {
                uint32_t step = total - offset;
                if (step > core::kRpcMaxChunkBytes) {
                    step = static_cast<uint32_t>(core::kRpcMaxChunkBytes);
                }
                size_t got = 0u;
                read_rc = deps_.storage->read_file(s_path_buf, offset,
                                                   s_chunk_data, step, got);
                if (read_rc != core::RpcStatus::Ok || got == 0u ||
                    got > step) {
                    ok = false;
                    if (read_rc == core::RpcStatus::Ok) {
                        read_rc = core::RpcStatus::Fs;
                    }
                    break;
                }
                uint8_t flags = 0u;
                if (offset == 0u) flags |= core::kRpcChunkFlagSof;
                if (offset + got >= total) flags |= core::kRpcChunkFlagEof;
                crc = utils::crc32_update(crc, s_chunk_data, got);
                if (!send_chunk_frame(session, cmd, view.seq, stream_id, total,
                                      offset, flags, s_chunk_data,
                                      static_cast<uint16_t>(got))) {
                    ok = false;
                    read_rc = core::RpcStatus::Fs;
                    break;
                }
                offset += static_cast<uint32_t>(got);
            }
            (void)send_transfer_done(
                session, stream_id, offset, utils::crc32_finalize(crc),
                ok ? core::RpcStatus::Ok : read_rc);
            break;
        }

        case core::RpcCmd::SdDelete: {
            if (deps_.storage == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::NoCard,
                                view.seq, nullptr, 0u);
                break;
            }
            if (view.payload_len == 0u ||
                view.payload_len >= sizeof(s_path_buf)) {
                (void)send_resp(session, cmd,
                                view.payload_len == 0u
                                    ? core::RpcStatus::BadArg
                                    : core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            std::memcpy(s_path_buf, view.payload, view.payload_len);
            s_path_buf[view.payload_len] = '\0';
            const core::RpcStatus rc =
                deps_.storage->delete_file(s_path_buf);
            (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
            break;
        }

        case core::RpcCmd::SdCapture: {
            if (deps_.camera == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            const char* path = nullptr;
            if (view.payload_len >= sizeof(s_path_buf)) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            if (view.payload_len != 0u) {
                std::memcpy(s_path_buf, view.payload, view.payload_len);
                s_path_buf[view.payload_len] = '\0';
                path = s_path_buf;
            }
            core::CaptureMeta meta{};
            const core::RpcStatus rc =
                deps_.camera->capture_to_sd(path, &meta);
            if (rc != core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
                break;
            }
            std::memset(out, 0, 88u);
            utils::wr32_le(out + 0, meta.width);
            utils::wr32_le(out + 4, meta.height);
            utils::wr32_le(out + 8, meta.format);
            utils::wr32_le(out + 12, meta.size_bytes);
            utils::wr32_le(out + 16, meta.crc32);
            utils::wr32_le(out + 20, meta.timestamp_ms);
            std::memcpy(out + 24, meta.path, 64u);
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            88u);
            break;
        }

        case core::RpcCmd::SdWriteFile: {
            if (deps_.storage == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::NoCard,
                                view.seq, nullptr, 0u);
                break;
            }
            if (view.payload_len < 2u ||
                view.payload_len > core::kRpcMaxPayload) {
                (void)send_resp(session, cmd, core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            const void* nul = std::memchr(view.payload, '\0',
                                          view.payload_len);
            if (nul == nullptr) {
                (void)send_resp(session, cmd, core::RpcStatus::BadArg,
                                view.seq, nullptr, 0u);
                break;
            }
            const size_t path_len = static_cast<size_t>(
                static_cast<const uint8_t*>(nul) - view.payload);
            if (path_len == 0u || path_len >= sizeof(s_path_buf)) {
                (void)send_resp(session, cmd,
                                path_len == 0u ? core::RpcStatus::BadArg
                                               : core::RpcStatus::BadLen,
                                view.seq, nullptr, 0u);
                break;
            }
            std::memcpy(s_path_buf, view.payload, path_len);
            s_path_buf[path_len] = '\0';
            const uint8_t* data_ptr = view.payload + path_len + 1u;
            const size_t data_len = view.payload_len - (path_len + 1u);
            const core::RpcStatus rc =
                deps_.storage->write_file(s_path_buf, data_ptr, data_len);
            if (rc != core::RpcStatus::Ok) {
                (void)send_resp(session, cmd, rc, view.seq, nullptr, 0u);
                break;
            }
            utils::wr32_le(out + 0, static_cast<uint32_t>(data_len));
            utils::wr32_le(out + 4, utils::crc32(data_ptr, data_len));
            (void)send_resp(session, cmd, core::RpcStatus::Ok, view.seq, out,
                            8u);
            break;
        }

        default:
            (void)send_resp(session, cmd, core::RpcStatus::Unsupported,
                            view.seq, nullptr, 0u);
            break;
    }
}

}  // namespace bk::protocol
