#include "drivers/camera_capture.hpp"

#include <cstring>

#include "config/board_config.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "rtos_pub.h"
}
#endif

namespace bk::drivers {

static constexpr uint32_t kJpegBufCap = 40u * 1024u;
static constexpr uint32_t kYuvStripeCap = 640u * 32u;

alignas(32) static uint8_t s_jpeg_buf[kJpegBufCap];
alignas(32) static uint8_t s_yuv_stripe[kYuvStripeCap];

#ifndef BK_HOST_TEST
static inline volatile uint32_t& reg32(uint32_t addr) noexcept {
    return *reinterpret_cast<volatile uint32_t*>(addr);
}

static constexpr uint32_t kIcuPeriClkMux = config::kMmioIcuBase + 0x00u;
static constexpr uint32_t kIcuPeriClkPwd = config::kMmioIcuBase + 0x08u;
static constexpr uint32_t kIcuIrqEnable = config::kMmioIcuBase + 0x40u;
static constexpr uint32_t kIcuPwdEjpeg = (1u << 22);

static constexpr uint32_t kEjpegPmCtrl = config::kMmioEjpegBase + 0x08u;
static constexpr uint32_t kEjpegIntEn = config::kMmioEjpegBase + 0x0Cu;
static constexpr uint32_t kEjpegIntStatus = config::kMmioEjpegBase + 0x10u;
static constexpr uint32_t kEjpegEncCtrl = config::kMmioEjpegBase + 0x14u;
static constexpr uint32_t kEjpegCfg = config::kMmioEjpegBase + 0x18u;
static constexpr uint32_t kEjpegXPixelCtrl = config::kMmioEjpegBase + 0x1Cu;
static constexpr uint32_t kEjpegYPixelCtrl = config::kMmioEjpegBase + 0x20u;
static constexpr uint32_t kEjpegByteCntPfrm = config::kMmioEjpegBase + 0x28u;
static constexpr uint32_t kEjpegRxFifo = config::kMmioEjpegBase + 0x2Cu;
static constexpr uint32_t kEjpegCfgFifoLo = config::kMmioEjpegBase + 0x30u;
static constexpr uint32_t kEjpegCfgFifoHi = config::kMmioEjpegBase + 0x34u;
static constexpr uint32_t kEjpegQuantBase = config::kMmioEjpegBase + 0x80u;

static constexpr uint32_t kYuvBufPmCtrl = config::kMmioYuvBufBase + 0x08u;
static constexpr uint32_t kYuvBufCtrl = config::kMmioYuvBufBase + 0x10u;
static constexpr uint32_t kYuvBufPixel = config::kMmioYuvBufBase + 0x14u;
static constexpr uint32_t kYuvBufHsyncCtrl = config::kMmioYuvBufBase + 0x18u;
static constexpr uint32_t kYuvBufVsyncCtrl = config::kMmioYuvBufBase + 0x1Cu;
static constexpr uint32_t kYuvBufDim2 = config::kMmioYuvBufBase + 0x20u;
static constexpr uint32_t kYuvBufEmBase = config::kMmioYuvBufBase + 0x24u;
static constexpr uint32_t kYuvBufEmBase2 = config::kMmioYuvBufBase + 0x28u;
static constexpr uint32_t kYuvBufEnable = config::kMmioYuvBufBase + 0x2Cu;
static constexpr uint32_t kYuvBufIntStatus = config::kMmioYuvBufBase + 0x34u;

/* GDMA base on BK7252N */
static constexpr uint32_t kGdmaBase = 0x00809000u;
static constexpr uint32_t kGdmaCh = 4u;
static constexpr uint32_t kGdmaReqJpegRx = 7u;

static constexpr uint32_t kIntFrameStart = (1u << 0);
static constexpr uint32_t kIntFrameEnd = (1u << 1);
static constexpr uint32_t kIntEndAlt = (1u << 6);
static constexpr uint32_t kIntErr = (1u << 7);
static constexpr uint32_t kIntClearMask = 0xFFu;

/* Stock quantization table extracted from app.bin 0x000FAC8C (32 words). */
static const uint32_t kQuantTable[32] = {
    0x120F0E14u, 0x12140D0Fu, 0x15171210u, 0x321E1814u,
    0x1C1C1E21u, 0x2E2C3D1Eu, 0x40493224u, 0x40474B4Cu,
    0x5A504546u, 0x55506273u, 0x4645566Du, 0x6D658864u,
    0x82817B77u, 0x8D604E81u, 0x967D8C97u, 0x7C817E73u,
    0x1E171715u, 0x213B1E1Au, 0x537C3B21u, 0x7C7C5346u,
    0x7C7C7C7Cu, 0x7C7C7C7Cu, 0x7C7C7C7Cu, 0x7C7C7C7Cu,
    0x7C7C7C7Cu, 0x7C7C7C7Cu, 0x7C7C7C7Cu, 0x7C7C7C7Cu,
    0x7C7C7C7Cu, 0x7C7C7C7Cu, 0x7C7C7C7Cu, 0x7C7C7C7Cu,
};

static void mux_dvp_pins() {
    /* BK7252N DVP pins: GPIO27..GPIO39 -> 2nd func (camera bus + MCLK/PCLK/SYNC) */
    for (uint32_t pin = 27u; pin <= 39u; ++pin) {
        uint32_t addr = (pin < 32u)
                            ? (config::kMmioGpioBase + 4u * pin)
                            : (config::kMmioGpioBase + 0xC0u + 4u * (pin - 32u));
        reg32(addr) = 0x48u;
    }
}

static void gdma_start_jpeg_rx(uint32_t dst_addr, uint32_t max_len) {
    uint32_t ch_base = kGdmaBase + kGdmaCh * 0x40u;
    reg32(kIcuIrqEnable) &= ~(1u << 15);
    reg32(ch_base + 0x00u) = 0u;
    reg32(ch_base + 0x18u) = (kGdmaReqJpegRx & 0x1Fu);
    reg32(ch_base + 0x04u) = dst_addr;
    reg32(ch_base + 0x08u) = kEjpegRxFifo;
    reg32(ch_base + 0x0Cu) = dst_addr;
    reg32(ch_base + 0x10u) = dst_addr + max_len;
    reg32(ch_base + 0x00u) = (((max_len - 1u) & 0xFFFFu) << 16) |
                             (1u << 11) | (1u << 9) | (2u << 6) |
                             (2u << 4) | (1u << 3) | 1u;
}

static void gdma_stop() {
    uint32_t ch_base = kGdmaBase + kGdmaCh * 0x40u;
    reg32(ch_base + 0x00u) = 0u;
}
#endif

void CameraCaptureDriver::bind(I2c1Driver& i2c, Gc0312Driver& sensor) noexcept {
    i2c_ = &i2c;
    sensor_ = &sensor;
    param_.width = 640;
    param_.height = 480;
    param_.quality = 60;
}

void CameraCaptureDriver::enable_mclk_and_dvp() {
#ifndef BK_HOST_TEST
    reg32(kEjpegCfg) &= ~(1u << 4);
    reg32(kIcuPeriClkPwd) &= ~kIcuPwdEjpeg;
    reg32(kIcuPeriClkMux) = (reg32(kIcuPeriClkMux) & 0xFFFCFFFFu) | (1u << 16);
    reg32(kIcuPeriClkMux) = (reg32(kIcuPeriClkMux) & 0xF8FFFFFFu) | (3u << 24);
    reg32(kEjpegPmCtrl) |= 1u;
    reg32(kEjpegIntEn) = 0u;
    reg32(kEjpegIntStatus) = reg32(kEjpegIntStatus);
    reg32(kEjpegIntEn) |= 0x20u;
    mux_dvp_pins();
    rtos_delay_milliseconds(20);
#endif
}

void CameraCaptureDriver::init_yuv_buf(uint32_t width, uint32_t height) {
#ifndef BK_HOST_TEST
    uint32_t x_blk = width >> 3;
    uint32_t y_blk = height >> 3;
    reg32(kYuvBufPmCtrl) |= 1u;
    uint32_t ctrl = reg32(kYuvBufCtrl);
    ctrl &= ~(0x0C00u | 0x000Cu | 0x0100u);
    reg32(kYuvBufCtrl) = ctrl;
    reg32(kYuvBufPixel) = (x_blk & 0xFFu) | ((y_blk & 0xFFu) << 8);
    reg32(kYuvBufHsyncCtrl) = (width << 16) + 1u;
    reg32(kYuvBufVsyncCtrl) = (height << 16) + 1u;
    uint32_t dim2 = reg32(kYuvBufDim2);
    dim2 &= ~0x0001FFFEu;
    dim2 |= ((x_blk & 0xFFu) << 1) | ((y_blk & 0xFFu) << 9);
    reg32(kYuvBufDim2) = dim2;
    reg32(kYuvBufCtrl) |= (1u << 19);
    uint32_t stripe = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(s_yuv_stripe));
    reg32(kYuvBufEmBase) = stripe;
    reg32(kYuvBufEmBase2) = stripe;
    reg32(kYuvBufEnable) |= 1u;
    reg32(kYuvBufDim2) &= ~1u;
    reg32(kYuvBufIntStatus) = reg32(kYuvBufIntStatus);
#else
    (void)width;
    (void)height;
#endif
}

void CameraCaptureDriver::init() {
    enable_mclk_and_dvp();
    if (i2c_) i2c_->init();
    sensor_ready_ = false;
}

core::RpcStatus CameraCaptureDriver::probe(core::CameraInfo& info) {
    enable_mclk_and_dvp();
    if (i2c_) i2c_->init();
    if (!sensor_) return core::RpcStatus::CamProbe;
#ifndef BK_HOST_TEST
    rtos_delay_milliseconds(30);
#endif
    core::RpcStatus st = sensor_->probe(info);
    if (st == core::RpcStatus::Ok && !sensor_ready_) {
        st = sensor_->apply_init_table();
        if (st == core::RpcStatus::Ok) {
            sensor_ready_ = true;
            info.detected = 1;
        }
    }
    return st;
}

core::RpcStatus CameraCaptureDriver::set_param(const core::CameraParam& param) {
    param_ = param;
    if (param_.width == 0) param_.width = 640;
    if (param_.height == 0) param_.height = 480;
    return core::RpcStatus::Ok;
}

core::RpcStatus CameraCaptureDriver::capture(const uint8_t*& out_data,
                                             uint32_t& out_len,
                                             core::CaptureMeta& out_meta) {
    out_data = nullptr;
    out_len = 0u;
    out_meta = core::CaptureMeta{};
#ifndef BK_HOST_TEST
    if (!sensor_ready_) {
        core::CameraInfo info{};
        core::RpcStatus st = probe(info);
        if (st != core::RpcStatus::Ok) return st;
    }

    uint32_t width = (param_.width == 320u) ? 320u : 640u;
    uint32_t height = (param_.height == 240u) ? 240u : 480u;
    uint32_t x_blk = width >> 3;
    uint32_t y_blk = height >> 3;

    std::memset(s_jpeg_buf, 0, kJpegBufCap);
    std::memset(s_yuv_stripe, 0, width * 32u);

    enable_mclk_and_dvp();
    init_yuv_buf(width, height);

    reg32(kEjpegCfg) &= ~(1u << 4);
    reg32(kEjpegPmCtrl) |= 0x03u;
    reg32(kEjpegEncCtrl) = 0x00140000u;
    reg32(kEjpegCfg) |= (1u << 5);
    reg32(kEjpegIntEn) |= (1u << 5);

    for (uint32_t i = 0; i < 32u; ++i) {
        reg32(kEjpegQuantBase + 4u * i) = kQuantTable[i];
    }

    uint32_t cfg = reg32(kEjpegCfg);
    cfg &= ~((0xFFu << 8) | (0xFFu << 24));
    cfg |= ((x_blk & 0xFFu) << 8) | ((y_blk & 0xFFu) << 24);
    reg32(kEjpegCfg) = cfg;

    reg32(kEjpegXPixelCtrl) = ((x_blk << 12) + 1u) & 0xFEFFFFFFu;
    reg32(kEjpegYPixelCtrl) = (y_blk << 12) + 1u;
    reg32(kEjpegIntEn) = (reg32(kEjpegIntEn) & ~0x0Cu) | 0x83u;
    reg32(kEjpegCfg) |= (1u << 16) | (1u << 5);
    reg32(kEjpegCfgFifoLo) = 0x00008C00u;
    reg32(kEjpegCfgFifoHi) = 0x00001400u;
    reg32(kEjpegCfg) |= 0x000E0000u;

    reg32(kEjpegIntStatus) = kIntClearMask;
    gdma_start_jpeg_rx(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(s_jpeg_buf)),
                       kJpegBufCap);
    reg32(kEjpegCfg) |= (1u << 4);

    bool done = false;
    bool err = false;
    for (uint32_t i = 0; i < 4000000u; ++i) {
        uint32_t st = reg32(kEjpegIntStatus);
        if ((st & kIntErr) != 0u) {
            err = true;
            reg32(kEjpegIntStatus) = st & kIntClearMask;
            break;
        }
        if ((st & (kIntFrameEnd | kIntEndAlt)) != 0u) {
            reg32(kEjpegIntStatus) = st & kIntClearMask;
            done = true;
            break;
        }
        if ((st & kIntFrameStart) != 0u) {
            reg32(kEjpegIntStatus) = kIntFrameStart;
        }
    }

    reg32(kEjpegCfg) &= ~(1u << 4);
    gdma_stop();

    if (!done) return err ? core::RpcStatus::CamCapture : core::RpcStatus::Timeout;

    uint32_t frame_len = reg32(kEjpegByteCntPfrm) + 1u;
    if (frame_len > kJpegBufCap) frame_len = kJpegBufCap;

    out_data = s_jpeg_buf;
    out_len = frame_len;
    out_meta.width = width;
    out_meta.height = height;
    out_meta.format = 1u; /* JPEG */
    out_meta.size_bytes = frame_len;
    out_meta.timestamp_ms = rtos_get_time();
    ++seq_counter_;
    return core::RpcStatus::Ok;
#else
    return core::RpcStatus::CamCapture;
#endif
}

core::RpcStatus CameraCaptureDriver::bus_reset() {
    sensor_ready_ = false;
#ifndef BK_HOST_TEST
    reg32(kEjpegCfg) &= ~(1u << 4);
    gdma_stop();
    reg32(kYuvBufEnable) &= ~1u;
    rtos_delay_milliseconds(10);
#endif
    enable_mclk_and_dvp();
    if (i2c_) i2c_->init();
    return core::RpcStatus::Ok;
}

}  // namespace bk::drivers
