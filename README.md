# BK7252NL Wi-Fi Camera (`LX-A9-0312-NL`)

Reverse-engineering notes and a layered **C++17** remote-camera firmware built on the official **Beken BK7252N FreeRTOS V9.0.0 SDK**, featuring wireless compressed **RBL (`algo=0x0101`) OTA**, TF-card storage & offline OTA, GPIO/SARADC telemetry, and **GC0312** JPEG capture over Wi-Fi.

## Hardware

| Component | Details |
| :--- | :--- |
| Board | `LX-A9-0312-NL` (`V1.3-20260911`) |
| SoC | `BK7252NL` (`QN48`, ARM968E-S / ARMv5TE LE, 2 MiB internal SiP Flash `0xEB6015`) |
| Sensor | `GC0312` (7-bit I2C addr `0x21`, chip ID `0xF0:0xF1 = 0xB310`) |
| OS / SDK | **FreeRTOS V9.0.0** (`bk_freertos_sdk_full`) — BLE disabled to focus on Wi-Fi + Camera + OTA |
| Peripherals | LED `GPIO22`, IR `GPIO7`, Keys `GPIO2`/`GPIO12`, Charge `GPIO4`, SD Detect `GPIO23`, SARADC, SDIO TF slot |

## Layered C++ Architecture (`firmware/`)

```text
firmware/
├── config/      # Static hardware pinout, Flash partition map, build defaults, GC0312 register table
├── utils/       # Pure header-only helpers: LE byte order, CRC-32 / FNV-1a, fixed RingBuffer
├── core/        # Domain status/Result<T>, shared POD types, hardware/service interfaces, RPC v1 codec
├── drivers/     # SDK-wrapped peripheral adapters (Flash, FaultHook, GPIO, SARADC, I2C1, GC0312, Capture, SDIO, Wi-Fi)
├── services/    # Business logic (Config A/B, BootGuard, Log, OTA, Auth, Monitor, Camera)
├── protocol/    # Stateful RPC stream decoder, command dispatcher, UART1 & TCP/UDP transports
├── app/         # Composition root (`app_main.cpp`) wiring layers and FreeRTOS tasks
├── tests/       # Host C++17 unit tests (`-fno-exceptions -fno-rtti`)
└── tools/       # `pack_ota_rbl.py` (0x0101 OTA packer) & `rpc_client.py` (remote CLI)
```

## Flash Map & Safety Whitelist

| Range | Region | Access |
| :--- | :--- | :--- |
| `0x000000..0x010FFF` | Factory Bootloader | **FORBIDDEN** (untouched) |
| `0x011000..0x131FFF` | `app` partition | Updated only by Bootloader OTA |
| `0x132000..0x1DFFFF` | `download` (696 KiB) | OTA staging (`algo=0x0101`) |
| `0x1E0000..0x1E0FFF` | `TLV\0` RF/MAC calibration | **FORBIDDEN** (untouched) |
| `0x1F8000..0x1FBFFF` | Field-base metadata (`cfg_a`, `cfg_b`, `boot_state`, `crash_record`) | Safe managed R/W |
| `0x1FE000..0x1FFFFF` | `EasyFlash` | **FORBIDDEN** (untouched) |

## Docs

- [AGENT_PROMPT_PATH_B.md](AGENT_PROMPT_PATH_B.md) — Current implementation guide & RPC v1 protocol summary (updated for FreeRTOS + C++17).
- [docs/architecture.md](docs/architecture.md) — Layer boundaries, design principles, and embedded C++ rules.

## Version History

- `0.1.3-ota` — Stage 1 baseline: FreeRTOS C core, Wi-Fi STA/SoftAP, RPC v1, verified wireless `0x0101` compressed OTA via factory Bootloader (`83.8 KiB/s`).
- `0.2.0` — Refactored into clean layered **C++17** architecture (`config/`, `utils/`, `core/`, `drivers/`, `services/`, `protocol/`, `app/`), 1,407 host unit tests, zero global constructors.
- `0.2.1` — Fixed official BK7252N `I2C1` mux (`GPIO20/21`), `SDIO` mux (`GFUNC_MODE_SD_HOST`), and `SARADC` callback driver.
- `0.2.2` — Switched camera capture to official BK7252N `EJPEG_DEV_NAME` + `yuv_buf` + `GDMA` pipeline (saved 20 KiB static `.bss`).
- `0.2.3` — Switched `I2C1` to official `I2C1_DEV_NAME` SDK driver (verified `GC0312` `0xF0=0xB3, 0xF1=0x10, 0xF3=0xFF, 0x44=0x02`).
- `0.2.4` — Enabled BK7252N `vddram` rail (`saradc_config_vddram_voltage`), diagnosed `GC0312` sync polarity `reg 0x46 = 0x03`, captured first valid `640x480` RGB JPEG photo over Wi-Fi.
- `0.3.0` — Persisted `reg 0x46 = 0x03` in `config/gc0312_regs.hpp`; verified cold-boot, zero-tweak `CAM_CAPTURE` (`640x480`, `crc_ok=True`, `ota_state=2`, `free_heap=346,592 B`).

## Next Optional Enhancements

- Wire full read/write FAT32 filesystem (replacing SDK's `#if CFG_USE_USB_HOST` stubbed `ff.c`) to enable TF-card offline JPEG saving and `/ota/update.rbl` offline upgrades (already wired in `OtaService::install_from_storage`).
- Enable `auth_required=1` with a provisioned key in `0x1F8000` `CFG2`.
