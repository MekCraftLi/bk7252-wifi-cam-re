#ifndef BK_CORE_STATUS_HPP
#define BK_CORE_STATUS_HPP

#include <cstdint>

namespace bk::core {

/* RPC v1 wire status codes (u16 LE), matching field_base rpc_v1.h. */
enum class RpcStatus : uint16_t {
    Ok = 0x0000,
    BadVer = 0x0001,
    BadCrc = 0x0002,
    BadLen = 0x0003,
    UnknownCmd = 0x0004,
    BadArg = 0x0005,
    Busy = 0x0006,
    Timeout = 0x0007,
    Unsupported = 0x0008,
    AuthRequired = 0x0010,
    AuthFail = 0x0011,
    ForbiddenDangerous = 0x0012,
    AddrNotAllowed = 0x0013,
    I2cNack = 0x0101,
    I2cTimeout = 0x0102,
    CamProbe = 0x0103,
    CamCapture = 0x0104,
    NoCard = 0x0105,
    Fs = 0x0106,
    OtaVerify = 0x0107,
    OtaTooLarge = 0x0108,
};

/* RPC v1 command / event IDs grouped per AGENT_PROMPT_PATH_B.md section 5. */
enum class RpcCmd : uint16_t {
    /* 0x00xx system / log / crash / diagnostics */
    Ping = 0x0001,
    SysInfo = 0x0002,
    Stats = 0x0003,
    LogPull = 0x0004,
    LogSetLevel = 0x0005,
    CrashGet = 0x0006,
    CrashClear = 0x0007,
    MemPeek = 0x0008,
    MemPoke = 0x0009,
    MemDump = 0x000A,
    SelfTestRun = 0x000B,
    SafeModeSet = 0x000C,
    Reboot = 0x00F0,
    FactoryReset = 0x00F1,

    /* 0x01xx auth / config */
    GetNonce = 0x0101,
    AuthLogin = 0x0102,
    CfgGet = 0x0110,
    CfgSet = 0x0111,
    CfgSave = 0x0112,

    /* 0x02xx OTA */
    OtaBegin = 0x0201,
    OtaChunk = 0x0202,
    OtaCommit = 0x0203,
    OtaAbort = 0x0204,
    OtaStatus = 0x0205,
    OtaFromSd = 0x0206,

    /* 0x03xx GPIO / SARADC / I2C1 */
    GpioGet = 0x0301,
    GpioSet = 0x0302,
    AdcRead = 0x0303,
    I2cScan = 0x0310,
    I2cRegRead = 0x0311,
    I2cRegWrite = 0x0312,

    /* 0x04xx camera */
    CamInfo = 0x0401,
    CamCapture = 0x0402,
    CamSetParam = 0x0403,
    CamBusReset = 0x0404,
    CamStreamStart = 0x0407,
    CamStreamStop = 0x0408,

    /* 0x05xx SDIO / TF card */
    SdInfo = 0x0501,
    SdList = 0x0502,
    SdReadFile = 0x0503,
    SdDelete = 0x0504,
    SdCapture = 0x0505,
    SdWriteFile = 0x0506,

    /* 0x80xx asynchronous events */
    EvtTransferDone = 0x8010,
    EvtGpioChange = 0x8001,
    EvtSdChange = 0x8002,
    EvtBatteryLow = 0x8003,
};

inline constexpr uint16_t to_u16(RpcStatus s) noexcept {
    return static_cast<uint16_t>(s);
}

inline constexpr uint16_t to_u16(RpcCmd c) noexcept {
    return static_cast<uint16_t>(c);
}

inline constexpr bool is_ok(RpcStatus s) noexcept {
    return s == RpcStatus::Ok;
}

inline constexpr bool is_error(RpcStatus s) noexcept {
    return s != RpcStatus::Ok;
}

/* Lightweight no-exceptions result wrapper. */
template <typename T>
struct Result {
    T value;
    RpcStatus status;

    constexpr bool ok() const noexcept { return status == RpcStatus::Ok; }
    constexpr explicit operator bool() const noexcept { return ok(); }

    static constexpr Result success(T v) noexcept {
        return Result{v, RpcStatus::Ok};
    }
    static constexpr Result failure(RpcStatus s) noexcept {
        return Result{T{}, s};
    }
};

template <>
struct Result<void> {
    RpcStatus status;

    constexpr bool ok() const noexcept { return status == RpcStatus::Ok; }
    constexpr explicit operator bool() const noexcept { return ok(); }

    static constexpr Result success() noexcept {
        return Result{RpcStatus::Ok};
    }
    static constexpr Result failure(RpcStatus s) noexcept {
        return Result{s};
    }
};

}  // namespace bk::core

#endif  // BK_CORE_STATUS_HPP
