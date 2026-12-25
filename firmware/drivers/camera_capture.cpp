#include "drivers/camera_capture.hpp"

#include <cstring>

#include "config/board_config.hpp"
#include "services/http_push.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "drv_model_pub.h"
#include "general_dma_pub.h"
#include "icu_pub.h"
#include "jpeg_encoder_pub.h"
#include "rtos_pub.h"
#include "sys_ctrl_pub.h"
extern void camera_power_on(void);
extern void saradc_disable_vddram_voltage(void);
/* Defined in SDK driver/jpeg/jpeg.c: set on JPEG_INT_ERR, normally cleared by
 * YUV_BUF vsync handler after its destructive mid-frame DMA stop/start. */
extern volatile uint8_t err_flag;
}
#endif

namespace bk::drivers {

static constexpr uint32_t kJpegBufCap = 40u * 1024u;
alignas(32) static uint8_t s_jpeg_buf[kJpegBufCap];

#ifndef BK_HOST_TEST
static DJPEG_DESC_ST s_ejpeg_cfg;
static DD_HANDLE s_ejpeg_hdl = DD_HANDLE_UNVALID;
static volatile bool s_frame_done = false;
static volatile uint32_t s_frame_len = 0u;
static volatile uint32_t s_sof_count = 0u;
static volatile uint32_t s_eof_count = 0u;
static volatile uint32_t s_node_bytes = 0u;
static volatile uint32_t s_last_raw_len = 0u;

static void on_node_full(void*, UINT32 newlen, UINT32, UINT32) {
    if (s_node_bytes + newlen <= kJpegBufCap) {
        s_node_bytes += newlen;
    }
}

static void on_start_frame() {
    s_sof_count++;
    s_node_bytes = 0u;
}

static void on_end_frame() {
    s_eof_count++;
    if (s_frame_done) return;
    UINT32 len = 0u;
    if (s_ejpeg_hdl != DD_HANDLE_UNVALID) {
        len = ddev_control(s_ejpeg_hdl, EJPEG_CMD_GET_FRAME_LEN, nullptr);
    }
    s_last_raw_len = len;
    if (len == 0u || len > kJpegBufCap) {
        len = s_node_bytes;
    }
    if (len > kJpegBufCap) len = kJpegBufCap;
    if (len >= 64u) {
        s_frame_len = len;
        s_frame_done = true;
    }
}

static uint32_t trim_jpeg_bounds(const uint8_t* buf, uint32_t len,
                                 uint32_t& out_start, bool& out_has_eoi) {
    out_start = 0u;
    out_has_eoi = false;
    if (!buf || len < 4u) return 0u;
    uint32_t soi = 0u;
    bool found_soi = false;
    for (uint32_t i = 0; i + 1u < len; ++i) {
        if (buf[i] == 0xFFu && buf[i + 1u] == 0xD8u) {
            soi = i;
            found_soi = true;
            break;
        }
    }
    if (!found_soi) return 0u;
    for (uint32_t i = len - 2u; i > soi + 1u; --i) {
        if (buf[i] == 0xFFu && buf[i + 1u] == 0xD9u) {
            out_start = soi;
            out_has_eoi = true;
            return (i + 2u) - soi;
        }
    }
    out_start = soi;
    return len - soi;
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
    /* Match BK7252N SDK camera_intf.c: power/clock EJPEG then ensure 3.5V vddram. */
    camera_power_on();
    saradc_config_vddram_voltage(PSRAM_VDD_3_5V);
    rtos_delay_milliseconds(80);
#endif
}

void CameraCaptureDriver::init_yuv_buf(uint32_t, uint32_t) {}

void CameraCaptureDriver::init() {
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
    if (st != core::RpcStatus::Ok) {
#ifndef BK_HOST_TEST
        rtos_delay_milliseconds(50);
#endif
        st = sensor_->probe(info);
    }
    if (st == core::RpcStatus::Ok && !sensor_ready_) {
        st = sensor_->apply_init_table();
        if (st == core::RpcStatus::Ok) {
            sensor_ready_ = true;
            info.detected = 1;
#ifndef BK_HOST_TEST
            /* GC0312 needs AEC/AGC frames to settle after re-init following
             * sleep; without warm-up the first JPEG is almost completely
             * black (the old IR/recapture path accidentally masked this). */
            rtos_delay_milliseconds(600);
#endif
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

    /* Retry up to 6 times if capture hits sync/FIFO/header corruption. */
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (!sensor_ready_) {
            core::CameraInfo info{};
            core::RpcStatus st = probe(info);
            if (st != core::RpcStatus::Ok) return st;
        }

        std::memset(s_jpeg_buf, 0, kJpegBufCap);
        std::memset(&s_ejpeg_cfg, 0, sizeof(s_ejpeg_cfg));
        s_ejpeg_cfg.rxbuf = s_jpeg_buf;
        s_ejpeg_cfg.rxbuf_len = static_cast<UINT16>(kJpegBufCap);
        s_ejpeg_cfg.node_len = kJpegBufCap;
        s_ejpeg_cfg.x_pixel = static_cast<UINT16>(width >> 3);
        s_ejpeg_cfg.y_pixel = static_cast<UINT16>(height >> 3);
        s_ejpeg_cfg.node_full_handler = on_node_full;
        s_ejpeg_cfg.start_frame_handler = on_start_frame;
        s_ejpeg_cfg.end_frame_handler = on_end_frame;
        s_ejpeg_cfg.dma_channel = GDMA_CHANNEL_5;

        s_frame_done = false;
        s_frame_len = 0u;
        s_sof_count = 0u;
        s_eof_count = 0u;
        s_node_bytes = 0u;
        s_last_raw_len = 0u;
        err_flag = false;

        UINT32 status = 0u;
        s_ejpeg_hdl = ddev_open(const_cast<char*>(EJPEG_DEV_NAME), &status,
                                reinterpret_cast<UINT32>(&s_ejpeg_cfg));
        if (s_ejpeg_hdl == DD_HANDLE_UNVALID) {
            rtos_delay_milliseconds(30);
            continue;
        }

        /* Disable SDK YUV_BUF vsync error reset (it does bk_dma_stop/start on a
         * live DMA channel and overwrites words in the JPEG stream); JPEG FIQ
         * still sets err_flag on JPEG_INT_ERR so we can reject bad frames. */
        UINT32 yuv_irq_bit = FIQ_YUV_BIT;
        sddev_control(ICU_DEV_NAME, CMD_ICU_INT_DISABLE, &yuv_irq_bit);
        err_flag = false;

        for (int i = 0; i < 80; ++i) {
            if (s_frame_done) break;
            rtos_delay_milliseconds(10);
        }
        if (s_frame_done) {
            /* Short EOF drain so DMA flushes FF D9, then stop DMA before any
             * formatting/logging can touch the bus. */
            rtos_delay_milliseconds(3);
        }

        ddev_close(s_ejpeg_hdl);
        s_ejpeg_hdl = DD_HANDLE_UNVALID;

        const uint32_t sof = s_sof_count;
        const uint32_t eof = s_eof_count;
        const bool hw_err = (err_flag != 0u);
        const bool frame_done = s_frame_done;
        const uint32_t sframe_len = s_frame_len;

        uint32_t search_len = (frame_done && sframe_len >= 64u)
                                  ? sframe_len
                                  : kJpegBufCap;
        uint32_t soi = 0u;
        bool has_eoi = false;
        uint32_t jpeg_len =
            trim_jpeg_bounds(s_jpeg_buf, search_len, soi, has_eoi);
        if (!has_eoi && search_len < kJpegBufCap) {
            jpeg_len = trim_jpeg_bounds(s_jpeg_buf, kJpegBufCap, soi, has_eoi);
        }
        const bool valid =
            frame_done && sof == 1u && eof == 1u && !hw_err && soi == 0u &&
            has_eoi && jpeg_len >= 512u &&
            bk::services::camera_jpeg_is_valid(s_jpeg_buf + soi, jpeg_len);

        bk_printf(
            "[cam] try=%d sof=%lu eof=%lu done=%u err=%u ok=%u len=%lu b0=%02x%02x%02x%02x\r\n",
            attempt, static_cast<unsigned long>(sof),
            static_cast<unsigned long>(eof), frame_done ? 1u : 0u,
            hw_err ? 1u : 0u, valid ? 1u : 0u,
            static_cast<unsigned long>(jpeg_len), s_jpeg_buf[0], s_jpeg_buf[1],
            s_jpeg_buf[2], s_jpeg_buf[3]);

        if (valid) {
            out_data = s_jpeg_buf + soi;
            out_len = jpeg_len;
            out_meta.width = width;
            out_meta.height = height;
            out_meta.format = 1u;
            out_meta.size_bytes = jpeg_len;
            out_meta.timestamp_ms = rtos_get_time();
            ++seq_counter_;
            return core::RpcStatus::Ok;
        }
        if (attempt < 4) {
            /* Let in-flight jpg err state settle before re-opening EJPEG. */
            rtos_delay_milliseconds(80);
        } else {
            bus_reset();
        }
    }

    return (s_eof_count == 0u) ? core::RpcStatus::Timeout
                               : core::RpcStatus::CamCapture;
#else
    return core::RpcStatus::CamCapture;
#endif
}

core::RpcStatus CameraCaptureDriver::bus_reset() {
    sensor_ready_ = false;
#ifndef BK_HOST_TEST
    if (s_ejpeg_hdl != DD_HANDLE_UNVALID) {
        ddev_close(s_ejpeg_hdl);
        s_ejpeg_hdl = DD_HANDLE_UNVALID;
    }
    rtos_delay_milliseconds(15);
#endif
    enable_mclk_and_dvp();
    if (i2c_) i2c_->init();
    return core::RpcStatus::Ok;
}

void CameraCaptureDriver::power_off() {
    sensor_ready_ = false;
#ifndef BK_HOST_TEST
    if (s_ejpeg_hdl != DD_HANDLE_UNVALID) {
        ddev_close(s_ejpeg_hdl);
        s_ejpeg_hdl = DD_HANDLE_UNVALID;
    }
    /* Do not disable vddram here: cutting ioldo corrupts subsequent EJPEG/DVP captures. */
#endif
}

}  // namespace bk::drivers
