#ifndef BK_CONFIG_BOARD_CONFIG_HPP
#define BK_CONFIG_BOARD_CONFIG_HPP

#include <cstdint>

namespace bk::config {

/* LX-A9-0312-NL (V1.3-20260911) pinout. */
inline constexpr uint8_t kPinLedBlue = 22;
inline constexpr uint8_t kPinIrLed = 7;
inline constexpr uint8_t kPinKeyMain = 2;
inline constexpr uint8_t kPinKeySafeMode = 12;
inline constexpr uint8_t kPinChargeStatus = 4;
inline constexpr uint8_t kPinSdDetect = 23;
inline constexpr uint8_t kPinI2c1Scl = 20;
inline constexpr uint8_t kPinI2c1Sda = 21;

/* GC0312 image sensor (7-bit SCCB / I2C1 address, chip ID 0xF0:0xF1). */
inline constexpr uint8_t kGc0312I2cAddr7 = 0x21;
inline constexpr uint16_t kGc0312ChipId = 0xB310;
inline constexpr uint8_t kGc0312ChipIdRegHigh = 0xF0;
inline constexpr uint8_t kGc0312ChipIdRegLow = 0xF1;

/* SARADC battery monitoring (channel 0 is VBAT through a 1:2 divider). */
inline constexpr uint8_t kAdcBatteryChannel = 0;
inline constexpr uint8_t kAdcBatteryDivider = 2;
inline constexpr uint32_t kAdcFullScaleMv = 2400;
inline constexpr uint32_t kAdcFullScaleCounts = 4096;
inline constexpr uint16_t kDefaultBatteryLowMv = 3400;
inline constexpr uint16_t kDefaultBatteryHysteresisMv = 100;

/* BK7252N peripheral MMIO base addresses (verified against stock app.bin). */
inline constexpr uint32_t kMmioSctrlBase = 0x00800000u;
inline constexpr uint32_t kMmioIcuBase = 0x00802000u;
inline constexpr uint32_t kMmioI2c1Base = 0x00802300u;
inline constexpr uint32_t kMmioGpioBase = 0x00802800u;
inline constexpr uint32_t kMmioSaradcBase = 0x00802C00u;
inline constexpr uint32_t kMmioSdioBase = 0x00802D00u;
inline constexpr uint32_t kMmioEjpegBase = 0x00A03000u;
inline constexpr uint32_t kMmioYuvBufBase = 0x00A04000u;

}  // namespace bk::config

#endif  // BK_CONFIG_BOARD_CONFIG_HPP
