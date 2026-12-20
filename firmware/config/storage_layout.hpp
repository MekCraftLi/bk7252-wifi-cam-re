#ifndef BK_CONFIG_STORAGE_LAYOUT_HPP
#define BK_CONFIG_STORAGE_LAYOUT_HPP

#include <cstdint>

namespace bk::config {

/* Verified 2 MiB SiP Flash (0xEB6015 / zg_th25q16b) layout on LX-A9-0312-NL.
 * Matches stock bootloader FAL table (0x0d32c) and SDK bk7231_partitions_2M. */
inline constexpr uint32_t kFlashTotalSize = 0x00200000u;
inline constexpr uint32_t kFlashSectorSize = 0x00001000u;

/* Strictly protected regions (NEVER erase or write from application code). */
inline constexpr uint32_t kBootloaderBase = 0x00000000u;
inline constexpr uint32_t kBootloaderEnd = 0x00011000u;

inline constexpr uint32_t kAppPhysBase = 0x00011000u;
inline constexpr uint32_t kAppPhysEnd = 0x00132000u;
inline constexpr uint32_t kAppLogicMaxSize = 0x00110000u; /* 1,088 KiB logical max */
inline constexpr uint32_t kAppRblHdrSize = 0x00000060u;   /* 96 B RBL header */

/* Raw OTA staging partition (NOT 34->32 CRC16). */
inline constexpr uint32_t kOtaDlBase = 0x00132000u;
inline constexpr uint32_t kOtaDlSize = 0x000AE000u; /* 696 KiB */
inline constexpr uint32_t kOtaDlEnd = kOtaDlBase + kOtaDlSize; /* 0x1E0000 */

/* Factory TLV\0 (RF cal, XTAL, LPF IQ, MAC) - READ ONLY. */
inline constexpr uint32_t kTlvBase = 0x001E0000u;
inline constexpr uint32_t kTlvEnd = 0x001E1000u;

/* SDK reserved sectors (kept untouched). */
inline constexpr uint32_t kSdkNetParamBase = 0x001E1000u;
inline constexpr uint32_t kSdkBleBondingBase = 0x001F0000u;

/* User-approved persistent metadata region (4 x 4 KiB = 16 KiB). */
inline constexpr uint32_t kMetaBase = 0x001F8000u;
inline constexpr uint32_t kCfgSlotAAddr = 0x001F8000u;
inline constexpr uint32_t kCfgSlotBAddr = 0x001F9000u;
inline constexpr uint32_t kBootStateAddr = 0x001FA000u;
inline constexpr uint32_t kCrashRecAddr = 0x001FB000u;
inline constexpr uint32_t kMetaEnd = 0x001FC000u;

/* Stock EasyFlash - DO NOT TOUCH. */
inline constexpr uint32_t kEasyFlashBase = 0x001FE000u;
inline constexpr uint32_t kEasyFlashEnd = 0x001FF000u;

constexpr bool in_range(uint32_t addr, uint32_t len, uint32_t base,
                        uint32_t end) noexcept {
    if (len == 0u) {
        return false;
    }
    if (addr < base || addr >= end) {
        return false;
    }
    return len <= (end - addr);
}

/* True iff [addr, addr + len) lies entirely inside an allowed write region:
 * OTA download [0x132000, 0x1E0000) or metadata [0x1F8000, 0x1FC000). */
constexpr bool is_allowed_range(uint32_t addr, uint32_t len) noexcept {
    if (in_range(addr, len, kOtaDlBase, kOtaDlEnd)) {
        return true;
    }
    return in_range(addr, len, kMetaBase, kMetaEnd);
}

static_assert(kOtaDlBase == kAppPhysEnd, "download must follow app");
static_assert(kOtaDlEnd == kTlvBase, "download must end before TLV");
static_assert((kOtaDlBase % kFlashSectorSize) == 0u, "OTA base align");
static_assert((kOtaDlSize % kFlashSectorSize) == 0u, "OTA size align");
static_assert(kMetaBase > kSdkBleBondingBase + kFlashSectorSize,
              "meta past BLE bond");
static_assert(kMetaEnd <= kEasyFlashBase, "meta must not overlap EasyFlash");
static_assert((kMetaBase % kFlashSectorSize) == 0u, "meta base align");
static_assert((kMetaEnd - kMetaBase) == 4u * kFlashSectorSize,
              "meta is 4 sectors");
static_assert(is_allowed_range(kOtaDlBase, kOtaDlSize), "download allowed");
static_assert(is_allowed_range(kMetaBase, kMetaEnd - kMetaBase), "meta allowed");
static_assert(!is_allowed_range(kBootloaderBase, 16u), "bootloader denied");
static_assert(!is_allowed_range(kAppPhysBase, 16u), "app denied");
static_assert(!is_allowed_range(kTlvBase, 16u), "TLV denied");
static_assert(!is_allowed_range(kEasyFlashBase, 16u), "EasyFlash denied");

}  // namespace bk::config

/* Convenience namespace alias for callers referring to the storage layout
 * module by name (bk::storage_layout::is_allowed_range). */
namespace bk::storage_layout {
using bk::config::is_allowed_range;
}  // namespace bk::storage_layout

#endif  // BK_CONFIG_STORAGE_LAYOUT_HPP
