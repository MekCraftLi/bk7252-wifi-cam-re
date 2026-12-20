#include "drivers/sdio_storage.hpp"

#include <cstring>

#include "config/board_config.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "diskio.h"
#include "drv_model_pub.h"
#include "gpio_pub.h"
#include "rtos_pub.h"
}
#endif

namespace bk::drivers {

#ifndef BK_HOST_TEST

static inline volatile uint32_t& reg32(uint32_t addr) noexcept {
    return *reinterpret_cast<volatile uint32_t*>(addr);
}

static constexpr uint32_t kIcuPeriClkPwd = config::kMmioIcuBase + 0x08u;
static constexpr uint32_t kIcuPwdSdio = (1u << 17);

static constexpr uint32_t kSdioCmdCtrl = config::kMmioSdioBase + 0x10u;
static constexpr uint32_t kSdioCmdArg = config::kMmioSdioBase + 0x14u;
static constexpr uint32_t kSdioCmdTimer = config::kMmioSdioBase + 0x18u;
static constexpr uint32_t kSdioRsp0 = config::kMmioSdioBase + 0x1Cu;
static constexpr uint32_t kSdioDataCtrl = config::kMmioSdioBase + 0x2Cu;
static constexpr uint32_t kSdioDataTimer = config::kMmioSdioBase + 0x30u;
static constexpr uint32_t kSdioIntStatus = config::kMmioSdioBase + 0x38u;
static constexpr uint32_t kSdioRxFifo = config::kMmioSdioBase + 0x40u;

static constexpr uint32_t kCmdClrMask = 0x07u;
static constexpr uint32_t kStRspEnd = (1u << 0);
static constexpr uint32_t kStNoRspEnd = (1u << 1);
static constexpr uint32_t kStRspTimeout = (1u << 2);
static constexpr uint32_t kStCmdCrcFail = (1u << 3);
static constexpr uint32_t kStRxNeedRead = (1u << 6);

static bool s_sd_hc = false;
static uint32_t s_sd_rca = 0u;
static uint8_t s_sector0[512];

static int sdio_cmd(uint8_t idx, uint32_t arg, bool wait_rsp, bool check_crc,
                    uint32_t* rsp_out) {
    reg32(kSdioIntStatus) = kCmdClrMask;
    reg32(kSdioCmdArg) = arg;
    reg32(kSdioCmdTimer) = 0x0000FFFFu;

    uint32_t ctrl = (static_cast<uint32_t>(idx & 0x3Fu) << 4);
    if (wait_rsp) ctrl |= (1u << 0);
    if (check_crc) ctrl |= (1u << 2);
    reg32(kSdioCmdCtrl) = ctrl;
    reg32(kSdioCmdCtrl) = ctrl | (1u << 3);

    uint32_t done = wait_rsp ? (kStRspEnd | kStRspTimeout)
                             : (kStNoRspEnd | kStRspTimeout);
    uint32_t st = 0;
    for (uint32_t i = 0; i < 200000u; ++i) {
        st = reg32(kSdioIntStatus);
        if ((st & done) != 0u) break;
    }
    if ((st & done) == 0u || (st & kStRspTimeout) != 0u) {
        reg32(kSdioIntStatus) = kCmdClrMask;
        return -1;
    }
    if (check_crc && (st & kStCmdCrcFail) != 0u) {
        reg32(kSdioIntStatus) = kCmdClrMask;
        return -2;
    }
    if (rsp_out && wait_rsp) *rsp_out = reg32(kSdioRsp0);
    reg32(kSdioIntStatus) = kCmdClrMask;
    return 0;
}

static void mux_sdio_pins() {
    /* Official BK7252N SDK mux: configures GPIO14..19 + GPIO_FUNC_CFG_MISC. */
    UINT32 param = GFUNC_MODE_SD_HOST;
    sddev_control(const_cast<char*>(GPIO_DEV_NAME), CMD_GPIO_ENABLE_SECOND, &param);
}

static bool sdio_read_block(uint32_t blk, uint8_t* buf512) {
    uint32_t addr = s_sd_hc ? blk : (blk << 9);
    reg32(kSdioIntStatus) = 0xFFFFFFFFu;
    reg32(kSdioDataTimer) = 0x001FFFFFu;
    reg32(kSdioDataCtrl) = (512u << 4) | 0x01u;

    uint32_t rsp = 0;
    if (sdio_cmd(17u, addr, true, true, &rsp) != 0) {
        reg32(kSdioDataCtrl) = 0u;
        return false;
    }
    auto* w = reinterpret_cast<uint32_t*>(buf512);
    uint32_t words = 0;
    for (uint32_t i = 0; i < 200000u && words < 128u; ++i) {
        if ((reg32(kSdioIntStatus) & kStRxNeedRead) != 0u) {
            w[words++] = reg32(kSdioRxFifo);
        }
    }
    reg32(kSdioDataCtrl) = 0u;
    return words == 128u;
}

static bool sdio_read_block_public(uint32_t blk, uint8_t* buf512) {
    return sdio_read_block(blk, buf512);
}
#endif

}  // namespace bk::drivers

#ifndef BK_HOST_TEST
extern "C" {
DSTATUS disk_initialize(uint8) { return RES_OK; }
DSTATUS disk_status(uint8) { return RES_OK; }
DRESULT disk_read(uint8, uint8* buff, uint32 sector, uint32 count) {
    for (uint32 i = 0; i < count; ++i) {
        if (!bk::drivers::sdio_read_block_public(sector + i, buff + (512u * i)))
            return RES_ERROR;
    }
    return RES_OK;
}
DRESULT disk_write(uint8, const uint8*, uint32, uint32) { return RES_WRPRT; }
DRESULT disk_ioctl(uint8, uint8, void*) { return RES_PARERR; }
}
#endif

namespace bk::drivers {

core::RpcStatus SdioStorageDriver::mount() {
#ifndef BK_HOST_TEST
    reg32(kIcuPeriClkPwd) &= ~kIcuPwdSdio;
    mux_sdio_pins();
    rtos_delay_milliseconds(10);

    s_sd_hc = false;
    s_sd_rca = 0;

    if (sdio_cmd(0u, 0u, false, false, nullptr) != 0) {
        mounted_ = false;
        return core::RpcStatus::NoCard;
    }
    rtos_delay_milliseconds(2);

    uint32_t rsp = 0;
    bool v2 = (sdio_cmd(8u, 0x1AAu, true, true, &rsp) == 0 &&
               (rsp & 0xFFu) == 0xAAu);

    bool ready = false;
    for (int i = 0; i < 50; ++i) {
        if (sdio_cmd(55u, 0u, true, true, &rsp) != 0) break;
        uint32_t arg = v2 ? 0x40FF8000u : 0x00FF8000u;
        if (sdio_cmd(41u, arg, true, false, &rsp) != 0) break;
        if ((rsp & (1u << 31)) != 0u) {
            s_sd_hc = (rsp & (1u << 30)) != 0u;
            ready = true;
            break;
        }
        rtos_delay_milliseconds(10);
    }
    if (!ready) {
        mounted_ = false;
        return core::RpcStatus::NoCard;
    }
    if (sdio_cmd(2u, 0u, true, false, &rsp) != 0) return core::RpcStatus::NoCard;
    if (sdio_cmd(3u, 0u, true, true, &rsp) != 0) return core::RpcStatus::NoCard;
    s_sd_rca = rsp & 0xFFFF0000u;
    if (sdio_cmd(7u, s_sd_rca, true, true, &rsp) != 0) {
        return core::RpcStatus::NoCard;
    }
    (void)sdio_cmd(16u, 512u, true, true, &rsp);

    if (!sdio_read_block(0u, s_sector0)) {
        mounted_ = false;
        return core::RpcStatus::Fs;
    }
    mounted_ = true;
    total_kb_ = 0u;
    free_kb_ = 0u;
    return core::RpcStatus::Ok;
#else
    return core::RpcStatus::NoCard;
#endif
}

core::RpcStatus SdioStorageDriver::info(core::SdInfo& out) {
    out = core::SdInfo{};
    out.mounted = mounted_ ? 1 : 0;
#ifndef BK_HOST_TEST
    out.card_type = s_sd_hc ? 2 : (mounted_ ? 1 : 0);
#endif
    out.capacity_bytes = total_kb_ * 1024u;
    out.free_bytes = free_kb_ * 1024u;
    return mounted_ ? core::RpcStatus::Ok : core::RpcStatus::NoCard;
}

core::RpcStatus SdioStorageDriver::list(const char*, core::SdFileEntry*, size_t,
                                        size_t& out_count) {
    out_count = 0;
    return mounted_ ? core::RpcStatus::Unsupported : core::RpcStatus::NoCard;
}

core::RpcStatus SdioStorageDriver::file_size(const char*, uint32_t& out_size) {
    out_size = 0;
    return mounted_ ? core::RpcStatus::Unsupported : core::RpcStatus::NoCard;
}

core::RpcStatus SdioStorageDriver::read_file(const char*, uint32_t, uint8_t*,
                                             size_t, size_t& out_read) {
    out_read = 0;
    return mounted_ ? core::RpcStatus::Unsupported : core::RpcStatus::NoCard;
}

core::RpcStatus SdioStorageDriver::write_file(const char*, const uint8_t*,
                                              size_t) {
    return mounted_ ? core::RpcStatus::Unsupported : core::RpcStatus::NoCard;
}

core::RpcStatus SdioStorageDriver::delete_file(const char*) {
    return mounted_ ? core::RpcStatus::Unsupported : core::RpcStatus::NoCard;
}

}  // namespace bk::drivers
