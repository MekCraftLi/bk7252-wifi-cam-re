#ifndef BK_DRIVERS_CAMERA_CAPTURE_HPP
#define BK_DRIVERS_CAMERA_CAPTURE_HPP

#include "core/interfaces.hpp"
#include "drivers/gc0312_driver.hpp"
#include "drivers/i2c1_driver.hpp"

namespace bk::drivers {

class CameraCaptureDriver final : public core::ICameraDriver {
   public:
    constexpr CameraCaptureDriver() noexcept = default;

    void bind(I2c1Driver& i2c, Gc0312Driver& sensor) noexcept;
    void init() override;
    core::RpcStatus probe(core::CameraInfo& info) override;
    core::RpcStatus set_param(const core::CameraParam& param) override;
    core::RpcStatus capture(const uint8_t*& out_data, uint32_t& out_len,
                            core::CaptureMeta& out_meta) override;
    core::RpcStatus bus_reset() override;
    void power_off();

   private:
    void enable_mclk_and_dvp();
    void init_yuv_buf(uint32_t width, uint32_t height);

    I2c1Driver* i2c_ = nullptr;
    Gc0312Driver* sensor_ = nullptr;
    core::CameraParam param_{};
    bool sensor_ready_ = false;
    uint32_t seq_counter_ = 0u;
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_CAMERA_CAPTURE_HPP
