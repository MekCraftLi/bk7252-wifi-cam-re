#ifndef BK_PROTOCOL_RPC_DISPATCHER_HPP
#define BK_PROTOCOL_RPC_DISPATCHER_HPP

#include <cstddef>
#include <cstdint>

#include "../core/interfaces.hpp"
#include "../core/rpc_codec.hpp"
#include "../core/status.hpp"
#include "../core/types.hpp"

namespace bk::services {
class AuthService;
class BootGuardService;
class CameraService;
class ConfigService;
class LogService;
class OtaService;
}  // namespace bk::services

namespace bk::protocol {

using RpcSendFn = bool (*)(void* ctx, const uint8_t* frame, size_t len);

/* Per-connection RPC session state. */
struct RpcSession {
    const char* transport_name;
    bool is_network;
    bool authed;
    uint32_t last_auth_seq;
    uint32_t session_nonce;
    RpcSendFn send;
    void* send_ctx;
};

/* Optional platform data merged into SYS_INFO (76 B payload). */
struct SysInfoExtra {
    uint8_t wifi_mode;
    uint8_t connected;
    int8_t rssi;
    char ip[16];
    uint8_t mac[6];
    uint32_t free_heap;
};

/* Optional platform hooks; all pointers may be left null for host tests. */
struct SystemHooks {
    void* ctx;
    void (*sys_info)(void* ctx, SysInfoExtra& out);
    /* Optional post-fill patch for the 24 B STATS payload. */
    void (*stats)(void* ctx, uint8_t out[24]);
    bool (*crash_get)(void* ctx, core::CrashRecord& out);
    bool (*crash_clear)(void* ctx);
    bool (*mem_peek)(void* ctx, uint32_t addr, uint32_t& value);
    bool (*mem_poke)(void* ctx, uint32_t addr, uint32_t value);
    bool (*mem_dump)(void* ctx, uint32_t addr, uint8_t* out, uint32_t len);
    void (*reboot)(void* ctx);
    bool (*factory_reset)(void* ctx);
    void (*set_power_save)(void* ctx, bool enable);
    bool (*cam_stream_start)(void* ctx, uint16_t interval_ms,
                             uint16_t ttl_sec, uint32_t& out_session_id,
                             uint16_t& out_port);
    void (*cam_stream_stop)(void* ctx);
    bool (*safe_mode_set)(void* ctx, uint8_t action);
};

struct DispatcherDeps {
    services::ConfigService* config;
    services::BootGuardService* boot_guard;
    services::LogService* log;
    services::OtaService* ota;
    services::AuthService* auth;
    services::CameraService* camera;
    core::IGpioDriver* gpio;
    core::ISaradcDriver* adc;
    core::II2cDriver* i2c;
    core::IStorageDriver* storage;
    core::ITimeSource* time;
    SystemHooks system;
};

/* Modular RPC v1 dispatcher for command groups 0x00xx..0x05xx.
 * TX/chunk/staging buffers are file-static fixed arrays in the .cpp (no
 * large stack allocations, no heap). Non-trivial global constructors: none
 * (constexpr constructor + explicit init()). */
class RpcDispatcher {
   public:
    constexpr RpcDispatcher() noexcept
        : deps_{},
          pending_reboot_(false),
          next_evt_seq_(1u),
          fallback_ms_(1000u) {}

    void init(const DispatcherDeps& deps) noexcept;
    void init_session(RpcSession& session, const char* transport_name,
                      bool is_network, RpcSendFn send,
                      void* send_ctx) noexcept;

    void dispatch_frame(RpcSession& session, const uint8_t* raw_frame,
                        const core::FrameView& view) noexcept;

    /* Encode an asynchronous EVENT frame and send it on the session. */
    bool emit_event(RpcSession& session, core::RpcCmd evt,
                    const uint8_t* payload, size_t len) noexcept;

    bool take_pending_reboot() noexcept;
    bool pending_reboot() const noexcept { return pending_reboot_; }

   private:
    uint32_t now_ms() noexcept;
    uint32_t current_free_heap() noexcept;

    bool send_resp(RpcSession& session, uint16_t cmd, core::RpcStatus status,
                   uint32_t seq, const uint8_t* payload,
                   uint16_t payload_len) noexcept;
    bool send_event_frame(RpcSession& session, uint16_t evt,
                          const uint8_t* payload,
                          uint16_t payload_len) noexcept;
    bool send_chunk_frame(RpcSession& session, uint16_t cmd, uint32_t seq,
                          uint32_t stream_id, uint32_t total_len,
                          uint32_t offset, uint8_t chunk_flags,
                          const uint8_t* data, uint16_t data_len) noexcept;
    bool send_transfer_done(RpcSession& session, uint32_t stream_id,
                            uint32_t sent, uint32_t crc,
                            core::RpcStatus status) noexcept;
    bool send_chunked_data(RpcSession& session, uint16_t cmd, uint32_t seq,
                           uint32_t stream_id, const uint8_t* data,
                           uint32_t len) noexcept;

    void handle_system(RpcSession& session, const uint8_t* raw_frame,
                       const core::FrameView& view) noexcept;
    void handle_auth_cfg(RpcSession& session, const uint8_t* raw_frame,
                         const core::FrameView& view) noexcept;
    void handle_ota(RpcSession& session, const core::FrameView& view) noexcept;
    void handle_peripheral(RpcSession& session,
                           const core::FrameView& view) noexcept;
    void handle_camera(RpcSession& session,
                       const core::FrameView& view) noexcept;
    void handle_storage(RpcSession& session,
                        const core::FrameView& view) noexcept;

    static bool is_public_cmd(uint16_t cmd) noexcept;
    static bool range_allowed(uint32_t addr, uint32_t len) noexcept;

    DispatcherDeps deps_;
    bool pending_reboot_;
    uint32_t next_evt_seq_;
    uint32_t fallback_ms_;
};

/* Adapter allowing MonitorService (IEventSink) to emit via a dispatcher. */
class RpcSessionEventSink final : public core::IEventSink {
   public:
    RpcSessionEventSink(RpcDispatcher& dispatcher, RpcSession& session) noexcept
        : dispatcher_(dispatcher), session_(session) {}

    void emit(core::RpcCmd evt, const uint8_t* payload,
              size_t len) override {
        (void)dispatcher_.emit_event(session_, evt, payload, len);
    }

   private:
    RpcDispatcher& dispatcher_;
    RpcSession& session_;
};

}  // namespace bk::protocol

#endif  // BK_PROTOCOL_RPC_DISPATCHER_HPP
