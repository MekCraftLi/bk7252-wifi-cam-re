#ifndef BK_STORAGE_LAYOUT_H
#define BK_STORAGE_LAYOUT_H

#include <stdint.h>

/* Verified 2 MiB SiP Flash (0xEB6015 / zg_th25q16b) layout on LX-A9-0312-NL.
 * Matches stock bootloader FAL table (0x0d32c) and SDK bk7231_partitions_2M. */
#define BK_FLASH_TOTAL_SIZE        0x00200000u
#define BK_FLASH_SECTOR_SIZE       0x00001000u

/* Strictly protected regions (NEVER erase or write from app). */
#define BK_BOOTLOADER_BASE         0x00000000u
#define BK_BOOTLOADER_END          0x00011000u

#define BK_APP_PHYS_BASE           0x00011000u
#define BK_APP_PHYS_END            0x00132000u
#define BK_APP_LOGIC_MAX_SIZE      0x00110000u /* 1,088 KiB logical max (excl 34->32 CRC) */
#define BK_APP_RBL_HDR_SIZE        0x00000060u /* 96 B RBL header */

/* Raw OTA staging partition (NOT 34->32 CRC16). */
#define BK_OTA_DL_BASE             0x00132000u
#define BK_OTA_DL_SIZE             0x000AE000u /* 696 KiB */
#define BK_OTA_DL_END              (BK_OTA_DL_BASE + BK_OTA_DL_SIZE) /* 0x1E0000 */

/* Factory TLV\0 (RF cal, XTAL, LPF IQ, MAC) — READ ONLY. */
#define BK_TLV_BASE                0x001E0000u
#define BK_TLV_END                 0x001E1000u

/* SDK reserved sectors (kept untouched). */
#define BK_SDK_NET_PARAM_BASE      0x001E1000u
#define BK_SDK_BLE_BONDING_BASE    0x001F0000u

/* User-approved independent persistent metadata region (4 x 4 KiB = 16 KiB).
 * Verified all 0xFF in master dump and outside SDK/EasyFlash partitions. */
#define BK_META_BASE               0x001F8000u
#define BK_CFG_SLOT_A_ADDR         0x001F8000u
#define BK_CFG_SLOT_B_ADDR         0x001F9000u
#define BK_BOOT_STATE_ADDR         0x001FA000u
#define BK_CRASH_REC_ADDR          0x001FB000u
#define BK_META_END                0x001FC000u

/* Stock EasyFlash — DO NOT TOUCH. */
#define BK_EASYFLASH_BASE          0x001FE000u
#define BK_EASYFLASH_END           0x001FF000u

/* Firmware version string reported via SYS_INFO / OTA_STATUS. */
#ifndef BK_FW_VERSION
#define BK_FW_VERSION              "0.1.0-base"
#endif

_Static_assert(BK_OTA_DL_BASE == BK_APP_PHYS_END, "download must follow app");
_Static_assert(BK_OTA_DL_END == BK_TLV_BASE, "download must end before TLV");
_Static_assert((BK_OTA_DL_BASE % BK_FLASH_SECTOR_SIZE) == 0, "OTA base align");
_Static_assert((BK_OTA_DL_SIZE % BK_FLASH_SECTOR_SIZE) == 0, "OTA size align");
_Static_assert(BK_META_BASE > BK_SDK_BLE_BONDING_BASE + BK_FLASH_SECTOR_SIZE, "meta past BLE bond");
_Static_assert(BK_META_END <= BK_EASYFLASH_BASE, "meta must not overlap EasyFlash");
_Static_assert((BK_META_BASE % BK_FLASH_SECTOR_SIZE) == 0, "meta base align");
_Static_assert((BK_META_END - BK_META_BASE) == 4u * BK_FLASH_SECTOR_SIZE, "meta is 4 sectors");

#endif /* BK_STORAGE_LAYOUT_H */
