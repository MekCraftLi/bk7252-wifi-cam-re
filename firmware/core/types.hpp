#ifndef BK_CORE_TYPES_HPP
#define BK_CORE_TYPES_HPP

#include <cstddef>
#include <cstdint>

#include "status.hpp"

namespace bk::core {

/* ---- Logging ------------------------------------------------------------ */

enum class LogLevel : uint8_t {
    Off = 0,
    Error = 1,
    Warn = 2,
    Info = 3,
    Debug = 4,
};

inline constexpr uint8_t kLogLevelMax = 4u;

/* ---- Configuration (CFG2 layout + battery_low_mv) ----------------------- */

inline constexpr uint8_t kCfgMagic0 = 0x43u; /* 'C' */
inline constexpr uint8_t kCfgMagic1 = 0x46u; /* 'F' */
inline constexpr uint8_t kCfgMagic2 = 0x47u; /* 'G' */
inline constexpr uint8_t kCfgMagic3 = 0x32u; /* '2' */
inline constexpr uint16_t kCfgVersion = 2u;

inline constexpr size_t kCfgSsidMax = 32u;
inline constexpr size_t kCfgPskMax = 64u;
inline constexpr size_t kCfgDeviceIdMax = 23u;
inline constexpr size_t kCfgAuthKeyMax = 32u;

enum class ConfigKey : uint8_t {
    UartBaud = 0x01,
    LogLevel = 0x02,
    UartMirror = 0x03,
    AuthRequired = 0x04,
    RpcPort = 0x05,
    StaTimeoutS = 0x06,
    BatteryLowMv = 0x07,
    StaSsid = 0x10,
    StaPsk = 0x11,     /* write-only via RPC */
    SoftApPsk = 0x12,  /* write-only via RPC */
    DeviceId = 0x13,
    AuthKey = 0x20,    /* write-only via RPC */
};

struct __attribute__((packed)) DeviceConfig {
    uint8_t magic[4];                         /* "CFG2" */
    uint16_t version;                         /* 2 */
    uint16_t reserved0;                       /* 0 */
    uint32_t seq;                             /* monotonic save counter */
    uint32_t uart_baud;                       /* default 115200 */
    uint16_t rpc_port;                        /* default 4242 */
    uint16_t sta_timeout_s;                   /* default 25 */
    uint8_t log_level;                        /* 0..4 (default 3=INFO) */
    uint8_t uart_mirror;                      /* 0=RPC silent, 1=mirror text */
    uint8_t auth_required;                    /* 0..1 */
    uint8_t auth_key_len;                     /* 0 or 16..32 */
    char sta_ssid[kCfgSsidMax + 1u];          /* NUL-terminated */
    char sta_psk[kCfgPskMax + 1u];            /* NUL-terminated */
    char softap_psk[kCfgPskMax + 1u];         /* NUL-terminated (empty=open) */
    char device_id[kCfgDeviceIdMax + 1u];
    uint8_t auth_key[kCfgAuthKeyMax];
    uint16_t battery_low_mv;                  /* default 3400 mV */
    uint8_t pad[3];                           /* align crc32 to 4 bytes */
    uint32_t crc32;                           /* IEEE CRC-32 over preceding bytes */
};

static_assert(sizeof(DeviceConfig) <= 512u, "DeviceConfig must stay compact");
static_assert(sizeof(DeviceConfig) == 252u, "DeviceConfig layout changed");
static_assert(offsetof(DeviceConfig, crc32) == 248u,
              "DeviceConfig crc32 offset");

/* ---- Boot guard state (legacy "BKST" layout) ---------------------------- */

inline constexpr uint32_t kBootStateMagic = 0x54534B42u; /* "BKST" */
inline constexpr uint16_t kBootStateVersion = 1u;
inline constexpr uint16_t kSafeFailThreshold = 3u;

inline constexpr uint32_t kSafeFlagGpio12 = (1u << 0);
inline constexpr uint32_t kSafeFlagFailCnt = (1u << 1);
inline constexpr uint32_t kSafeFlagManual = (1u << 2);
inline constexpr uint32_t kSafeFlagCrash = (1u << 3);

enum class BootOtaState : uint32_t {
    Idle = 0,
    PendingConfirm = 1,
    Confirmed = 2,
};

struct __attribute__((packed)) BootState {
    uint32_t magic;
    uint16_t ver;
    uint16_t fail_cnt;
    uint32_t last_reset_reason;
    uint32_t safe_mode_flags;
    BootOtaState ota_state;
    char pending_ver[24];
    uint32_t crc32;
};

static_assert(sizeof(BootState) == 48u, "BootState layout changed");

/* ---- Crash record (legacy "CRSH" layout) -------------------------------- */

inline constexpr uint32_t kCrashMagic = 0x48535243u; /* "CRSH" */
inline constexpr uint16_t kCrashVersion = 1u;
inline constexpr uint16_t kExcUdef = 1u;
inline constexpr uint16_t kExcPabt = 2u;
inline constexpr uint16_t kExcDabt = 3u;

struct __attribute__((packed)) CrashRecord {
    uint32_t magic;
    uint16_t ver;
    uint16_t exc_type;
    uint32_t uptime_ms;
    uint16_t last_cmd;
    uint16_t reserved;
    uint32_t pc;
    uint32_t lr;
    uint32_t sp;
    uint32_t spsr;
    uint32_t r[13];
    uint32_t crc32;
};

static_assert(sizeof(CrashRecord) == 88u, "CrashRecord layout changed");

/* ---- RBL OTA header & status ------------------------------------------- */

inline constexpr size_t kRblHeaderSize = 96u;
inline constexpr uint16_t kRblAlgoGzipPlain = 0x0101u;

struct __attribute__((packed)) RblHeader {
    uint8_t magic[4];      /* "RBL\0" */
    uint16_t algo;         /* 0x0101 */
    uint16_t pad;          /* 0x0000 */
    uint32_t timestamp;
    char part_name[16];    /* "app" */
    char fw_ver[24];
    char prod_code[24];
    uint32_t pkg_crc;      /* IEEE CRC-32 of [0x60 .. 0x60 + size_pkg) */
    uint32_t hash;         /* FNV1a-32 of decompressed raw app */
    uint32_t size_raw;     /* 1 .. 0x110000 */
    uint32_t size_pkg;     /* 1 .. 0x0AE000 - 96 */
    uint32_t hdr_crc;      /* IEEE CRC-32 of [0x00 .. 0x5B] */
};

static_assert(sizeof(RblHeader) == kRblHeaderSize, "RBL header must be 96 B");

enum class OtaState : uint8_t {
    Idle = 0,
    Receiving = 1,
    Verified = 2,
    Error = 3,
};

struct OtaStatus {
    OtaState state;
    uint8_t has_sha256;
    uint8_t reserved[2];
    uint32_t total_len;
    uint32_t bytes_written;
    uint32_t last_err;
    uint8_t expected_sha256[32];
    char pending_ver[24];
};

/* ---- Monitor / hardware snapshots --------------------------------------- */

struct GpioSnapshot {
    uint8_t key_main;
    uint8_t key_safe_mode;
    uint8_t charge_status;
    uint8_t sd_detect;
    uint8_t led_blue;
    uint8_t ir_led;
    uint8_t reserved[2];
};

struct BatteryReading {
    uint16_t millivolts;
    uint16_t raw;
    uint8_t valid;
    uint8_t channel;
    uint8_t reserved[2];
};

struct SdInfo {
    uint8_t mounted;
    uint8_t card_type;
    uint16_t reserved;
    uint32_t capacity_bytes;
    uint32_t free_bytes;
};

struct SdFileEntry {
    char name[64];
    uint32_t size;
    uint8_t is_dir;
    uint8_t reserved[3];
};

/* ---- Camera domain ------------------------------------------------------ */

struct CameraParam {
    uint8_t brightness;
    uint8_t contrast;
    uint8_t saturation;
    uint8_t exposure;
    uint8_t gain;
    uint8_t awb;
    uint8_t mirror;
    uint8_t flip;
    uint16_t width;
    uint16_t height;
    uint8_t quality;
    uint8_t reserved[3];
};

struct CameraInfo {
    uint16_t chip_id;
    uint8_t i2c_addr;
    uint8_t detected;
    uint16_t width;
    uint16_t height;
    uint8_t format;
    uint8_t reserved[3];
    uint32_t max_frame_bytes;
};

struct CaptureMeta {
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t size_bytes;
    uint32_t crc32;
    uint32_t timestamp_ms;
    char path[64];
};

}  // namespace bk::core

#endif  // BK_CORE_TYPES_HPP
