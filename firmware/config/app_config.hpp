#ifndef BK_CONFIG_APP_CONFIG_HPP
#define BK_CONFIG_APP_CONFIG_HPP

#include <cstddef>
#include <cstdint>

#ifndef BK_FW_VERSION
#define BK_FW_VERSION "0.2.0"
#endif

namespace bk::config {

inline constexpr char kFirmwareVersion[] = BK_FW_VERSION;

/* FreeRTOS task stack sizes in bytes (no >512 B local arrays on task stacks). */
inline constexpr uint32_t kStackRpcTcp = 6144;
inline constexpr uint32_t kStackRpcUart = 3072;
inline constexpr uint32_t kStackRpcUdp = 2560;
inline constexpr uint32_t kStackSupervisor = 3072;
inline constexpr uint32_t kStackMonitor = 2048;

/* Network defaults. */
inline constexpr uint16_t kDefaultTcpPort = 4242;
inline constexpr uint16_t kDefaultUdpPort = 4243;
inline constexpr uint16_t kDefaultUdpStreamPort = 4244;
inline constexpr uint32_t kDefaultUartBaud = 115200;
inline constexpr uint16_t kDefaultStaTimeoutS = 25;

/* Logging ring size in bytes. */
inline constexpr size_t kLogRingSize = 8192;

/* RPC v1 framing limits (16 B header + payload + 16 B auth_tag + 4 B CRC32). */
inline constexpr size_t kRpcHeaderSize = 16;
inline constexpr size_t kRpcAuthTagSize = 16;
inline constexpr size_t kRpcCrc32Size = 4;
inline constexpr size_t kMaxPayloadSize = 1024;
inline constexpr size_t kMaxFrameSize =
    kRpcHeaderSize + kMaxPayloadSize + kRpcAuthTagSize + kRpcCrc32Size;
inline constexpr size_t kMaxChunkData = 1008; /* kMaxPayloadSize - chunk hdr */

/* RBL OTA paths and timeouts. */
inline constexpr char kOtaUpdatePath[] = "/ota/update.rbl";
inline constexpr uint32_t kRpcTcpTimeoutMs = 3000;
inline constexpr uint32_t kRpcUartTimeoutMs = 2000;
inline constexpr uint32_t kUdpDiscoveryTimeoutMs = 2000;
inline constexpr uint32_t kOtaBeginTimeoutMs = 25000;
inline constexpr uint32_t kOtaChunkTimeoutMs = 10000;
inline constexpr uint32_t kOtaCommitTimeoutMs = 20000;
inline constexpr uint32_t kRebootDelayMs = 500;
inline constexpr uint32_t kMonitorPollMs = 100;

/* Low-power sampling, periodic push, OTA grace windows & Safe Mode key. */
inline constexpr uint32_t kBatterySampleIntervalMs = 30000u; /* 30 seconds */
inline constexpr uint32_t kPushIntervalMs = 600000u;         /* 10 minutes */
inline constexpr uint32_t kPushWifiWaitMs = 25000u;          /* STA connect */
inline constexpr uint32_t kPushHttpTimeoutMs = 12000u;       /* HTTP I/O */
inline constexpr uint32_t kBootOnlineGraceMs = 30000u;       /* Boot OTA window */
inline constexpr uint32_t kPostPushOtaWindowMs = 15000u;     /* Post-push OTA */
inline constexpr uint32_t kRpcActivityHoldMs = 60000u;       /* Active RPC hold */
inline constexpr uint32_t kModeWakeHoldMs = 5000u;           /* GPIO wake grace */
inline constexpr uint32_t kSafeKeyLongPressMs = 3000u;       /* 3s hold -> Safe */
inline constexpr bool kRequireSafeModeForOta = false;        /* Allow OTA always */
inline constexpr char kDefaultDeviceId[] = "cam-bk7252nl-01";
inline constexpr char kDefaultPushHost[] = "192.168.10.142";
inline constexpr uint16_t kDefaultPushPort = 8780u;
inline constexpr char kDefaultPushImagePath[] = "/api/v1/camera/push";
inline constexpr char kDefaultPushMetricsPath[] = "/api/v1/ingest/metrics";
inline constexpr char kDefaultServerStatusPath[] = "/api/v1/status";

}  // namespace bk::config

#endif  // BK_CONFIG_APP_CONFIG_HPP
