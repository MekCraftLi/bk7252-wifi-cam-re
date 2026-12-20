# 开发与逆向工程指南：BK7252N FreeRTOS + C++17 分层固件（路径 B）

> 说明：本文件已从早期的 **RT-Thread + C 设想** 更新为当前**已实机验证的 FreeRTOS V9.0.0 + C++17 分层架构**，作为本仓库（`https://github.com/MekCraftLi/bk7252-wifi-cam-re.git`）的权威工程说明。

---

## 1. 架构决策与当前实机状态

- **硬件平台**：`LX-A9-0312-NL` (`V1.3-20260911`) 摄像头主板，SoC 为 **BK7252NL (`QN48`, ARM968E-S / ARMv5TE LE, 2 MiB 内部 SiP Flash `0xEB6015`)**，图像传感器为 **GC0312**（7-bit I2C 地址 `0x21`，芯片 ID `0xF0:0xF1 = 0xB310`）。
- **已选定并实机跑通的底座：Beken 官方 FreeRTOS V9.0.0 SDK (`bk_freertos_sdk_full`) + C++17 分层架构**
  - **不再使用 RT-Thread**；复用原厂闭源 Wi-Fi / RF / 校准库，保留 `TLV\0` (`0x1E0000`) 与 `EasyFlash` (`0x1FE000`)。
  - **BLE 默认关闭**（`-Wl,-wrap,ble_entry`），专注 Wi-Fi + 无线 OTA + TF 卡 + 摄像头抓拍。
  - **C++17 嵌入式约束**：`-std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit`；不使用依赖 `.init_array` 的非平凡全局构造函数（全部采用 `constexpr` 默认构造 + 显式 `init()`）；严禁在 FreeRTOS 任务栈上分配 `> 512 B` 的局部数组。
- **已验证实机基线 (`0.1.3-ota`)**：
  - 板子通过 STA 联网（当前 IP `192.168.10.143:4242`，UDP 发现端口 `4243`），`fail_cnt = 0`，`ota_state = 2 (CONFIRMED)`，`free_heap ≈ 394 KB`。
  - **已实机跑通免拆机无线压缩 OTA（`RBL algo=0x0101`）**：`0.1.2-ota → 0.1.3-ota` 通过原厂 Bootloader 以 **83.8 KiB/s** 升级成功。
  - **TF 卡已插入**，可在驱动接入后用于离线抓拍落盘、日志转存与本地 `update.rbl` 离线升级。

---

## 2. 分层目录规范（`firmware/`）

1. **配置层 `firmware/config/`**：`board_config.hpp`（引脚映射）、`storage_layout.hpp`（Flash 分区白名单）、`app_config.hpp`（默认参数/栈大小/版本号）、`gc0312_regs.hpp`（传感器初始化表）。
2. **工具层 `firmware/utils/`**：纯头文件、无硬件依赖：`byte_order.hpp`、`crc.hpp`（IEEE CRC-32 / FNV-1a）、`ring_buffer.hpp`。
3. **核心层 `firmware/core/`**：`status.hpp`（错误码与 `Result<T>`）、`types.hpp`（通用 POD 数据结构）、`interfaces.hpp`（驱动/传输/事件抽象接口）、`rpc_codec.hpp`（RPC v1 编解码封装）。
4. **驱动层 `firmware/drivers/`**：封装 SDK C 驱动：`FlashDriver`、`FaultHook`、`GpioDriver`、`SaradcDriver`、`I2c1Driver`、`Gc0312Driver`、`CameraCaptureDriver`、`SdioStorageDriver`、`WifiDriver`。
5. **业务层 `firmware/services/`**：只依赖 `core/`、`config/`、`utils/`，可脱离硬件在 Linux 上用 `g++` 单元测试：`ConfigService`（A/B 双扇区配置）、`BootGuardService`、`LogService`、`OtaService`（支持 RPC 与 TF 卡双源）、`AuthService`、`MonitorService`、`CameraService`。
6. **协议与传输层 `firmware/protocol/`**：`RpcStreamRx`、`RpcDispatcher`、`transport_uart1.cpp`、`transport_net.cpp`。
7. **应用装配层 `firmware/app/`**：`app_main.cpp`（依赖注入装配 + FreeRTOS 任务创建）。

---

## 3. Flash 分区安全边界（2 MiB `0xEB6015`）

| 地址范围 | 分区 | 权限 |
| :--- | :--- | :--- |
| `0x000000..0x010FFF` | 原厂 Bootloader | **严禁擦写** |
| `0x011000..0x131FFF` | `app` 固件执行区 | 仅由原厂 Bootloader 解压更新 |
| `0x132000..0x1DFFFF` | `download` (696 KiB) | 允许（OTA 暂存区，`RBL algo=0x0101`） |
| `0x1E0000..0x1E0FFF` | `TLV\0` RF/MAC 校准 | **严禁擦写** |
| `0x1F8000..0x1FBFFF` | 元数据区 (`cfg_a`/`cfg_b`/`boot_state`/`crash_record`) | 允许（经 `FlashDriver` 白名单保护） |
| `0x1FE000..0x1FFFFF` | `EasyFlash` | **严禁擦写** |

---

## 4. RBL 压缩 OTA 规范（实机已验证）

- **算法标识**：`algo = 0x0101`（`gzip -9` + `bit0=1` + 末尾 1..16 B PKCS7 填充，适配原厂 Bootloader `0x060d0` EOF 去填充逻辑）。
- **校验字段**：`hash = FNV1a-32(raw)`，`pkg_crc = CRC32(payload)`，`hdr_crc = CRC32(hdr[0:0x5C])`。
- **原子提交顺序**：擦写 `[0x60 .. total_len)` → 从 Flash 流式读回校验 `pkg_crc` → **最后写入 96 B RBL 头到 `0x132000` 并读回核对** → 置 `boot_state.ota_state = PENDING_CONFIRM` → 触发 `bk_reboot()`。

---

## 5. RPC v1 协议要点

- 小端序，`magic = "BK" (0x4B42)`，`ver = 0x01`，固定 16 B 头 + `payload` + 可选 16 B `auth_tag` (`HMAC-SHA256` 截断) + 4 B IEEE CRC-32。
- 控制帧与数据分流：JPEG 抓拍、日志拉取、TF 卡文件拉取统一走 `DATA_CHUNK`（`<= 1008 B` 分片）+ `EVT_TRANSFER_DONE`（整帧 CRC32 校验）。
- 完整命令组：
  - `0x00xx` 系统 / 日志 / 故障 / 诊断（`PING`、`SYS_INFO`、`STATS`、`LOG_PULL`、`CRASH_GET/CLEAR`、`MEM_PEEK/POKE/DUMP`、`SELFTEST_RUN`）
  - `0x01xx` 鉴权 / 配置（`GET_NONCE`、`AUTH_LOGIN`、`CFG_GET/SET/SAVE`）
  - `0x02xx` OTA（`OTA_BEGIN`、`OTA_CHUNK`、`OTA_COMMIT`、`OTA_ABORT`、`OTA_STATUS`、`OTA_FROM_SD`）
  - `0x03xx` GPIO / SARADC / I2C1（`GPIO_GET/SET`、`ADC_READ`、`I2C_SCAN`、`I2C_REG_READ/WRITE`）
  - `0x04xx` 摄像头（`CAM_INFO`、`CAM_CAPTURE`、`CAM_SET_PARAM`、`CAM_BUS_RESET`）
  - `0x05xx` TF 卡 / SDIO（`SD_INFO`、`SD_LIST`、`SD_READ_FILE`、`SD_DELETE`、`SD_CAPTURE`）
  - `0x80xx` 异步事件（`EVT_TRANSFER_DONE`、`EVT_GPIO_CHANGE`、`EVT_SD_CHANGE`、`EVT_BATTERY_LOW`）

---

## 6. 密钥与安全边界

- Wi-Fi SSID / 密码与设备鉴权密钥仅存放在未跟踪的 `Mek-Host:D:\Program\camera\firmware_freertos\base\local_wifi_cfg.h` 与设备 Flash `0x1F8000` 配置区，**严禁提交进 Git 仓库**。
- `CFG_GET` 对敏感字段（`auth_key`）仅返回脱敏状态。
