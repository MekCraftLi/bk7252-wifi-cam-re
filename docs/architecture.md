# Architecture & Design Principles

## 1. Dependency Rule

Dependencies point strictly **inward/downward** toward abstractions:

```text
app/  ──►  protocol/  ──►  services/  ──►  core/  ──►  utils/
  │                            │             ▲
  └──►  drivers/  ─────────────┴─────────────┘
            │
            └──►  config/
```

- **`config/`**: Single source of truth for static hardware & build constants (`board_config.hpp`, `storage_layout.hpp`, `app_config.hpp`, `gc0312_regs.hpp`). No runtime logic.
- **`utils/`**: Pure, header-only, platform-independent utilities (`byte_order.hpp`, `crc.hpp`, `ring_buffer.hpp`). Zero hardware or OS dependencies.
- **`core/`**: Domain types, strong error enum (`RpcStatus`), lightweight `Result<T>` (no exceptions), pure virtual interfaces (`IFlashBackend`, `IGpioDriver`, `ISaradcDriver`, `II2cDriver`, `ICameraDriver`, `IStorageDriver`, `ITransport`, `IEventSink`), and RPC v1 frame/chunk codec wrapper.
- **`drivers/`**: Thin C++ adapters wrapping `BK7252N` FreeRTOS SDK C drivers (`BkDriverFlash`, `BkDriverGpio`, `saradc`, `i2c1_bk7252n`, `yuv_buf`/`jpeg`, `sd_card`/`fatfs`, `wlan_ui`). Each driver exposes an explicit `init()` method and enforces hardware invariants (e.g. Flash whitelist).
- **`services/`**: Pure business logic depending **only** on `core/`, `config/`, and `utils/`. Fully unit-testable on Linux host with fake drivers via `g++`.
- **`protocol/`**: Wire framing (`RpcStreamRx`), command routing (`RpcDispatcher`), auth & dangerous-operation gating, chunked data transfer, and transport bindings (`UART1`, `TCP :4242`, `UDP :4243`).
- **`app/`**: Composition root (`app_main.cpp`) owning concrete driver/service instances, wiring dependencies via references/interfaces, and launching FreeRTOS tasks.

## 2. Embedded C++17 Discipline (ARM968E-S / FreeRTOS)

- Compiler flags: `-std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit`.
- **No static global constructors** with side effects (vendor linker script `bk7252n_bsp.lds` intentionally omits `.init_array`). All singletons/objects use `constexpr` default constructors and explicit `init()`.
- **No large stack buffers** (`> 512 B` forbidden on FreeRTOS task stacks — lessons learned from the `0.1.1-base` `rpc_tcp` stack overflow). Large frame/chunk/log/JPEG buffers live in `static` storage guarded by mutexes or dedicated ownership.
- **No silent heap churn**: Core RPC, ring buffers, and OTA streaming operate on fixed-capacity buffers.
- **Clean C ABI boundary**: Only SDK callbacks, FreeRTOS task entry points, and linker `--wrap` hooks use `extern "C"`.

## 3. Verification Strategy

1. **Host tests (`g++`)**: Compile `config/`, `utils/`, `core/`, `services/`, and `protocol/` on Linux with `-std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -DBK_HOST_TEST` against in-memory fakes.
2. **Cross-build (`arm-none-eabi-g++` on `Mek-Host`)**: Build `bk7252n_app.elf` / `.bin`, inspect ELF stack usage & binary size headroom against `download` partition (`712,704 B`).
3. **Pack & OTA**: `pack_ota_rbl.py` packs `algo=0x0101` RBL (verified by simulated bootloader CRC/inflation check) and deploys wirelessly over `192.168.10.143:4242`.
