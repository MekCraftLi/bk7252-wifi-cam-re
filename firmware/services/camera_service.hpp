#ifndef BK_SERVICES_CAMERA_SERVICE_HPP
#define BK_SERVICES_CAMERA_SERVICE_HPP

#include <cstddef>
#include <cstdint>

#include "../core/interfaces.hpp"
#include "../core/types.hpp"

namespace bk::services {

/* High-level camera coordinator over ICameraDriver + IStorageDriver. */
class CameraService {
   public:
    struct Stats {
        uint32_t captures;
        uint32_t capture_errors;
        uint32_t sd_writes;
        uint32_t sd_write_errors;
        uint32_t bus_resets;
        uint32_t param_updates;
    };

    constexpr CameraService() noexcept
        : cam_(nullptr),
          storage_(nullptr),
          time_(nullptr),
          stats_{},
          last_param_{},
          param_valid_(false) {}

    void init(core::ICameraDriver* cam, core::IStorageDriver* storage,
              core::ITimeSource* time = nullptr) noexcept;

    core::RpcStatus probe(core::CameraInfo& info) noexcept;
    core::RpcStatus capture(const uint8_t*& out_data, uint32_t& out_len,
                            core::CaptureMeta* out_meta = nullptr) noexcept;
    core::RpcStatus capture_to_sd(const char* filename,
                                  core::CaptureMeta* out_meta = nullptr) noexcept;
    core::RpcStatus bus_reset() noexcept;
    core::RpcStatus set_param(const core::CameraParam& param) noexcept;

    const Stats& stats() const noexcept { return stats_; }
    const core::CameraParam& last_param() const noexcept { return last_param_; }
    bool has_param() const noexcept { return param_valid_; }

   private:
    core::ICameraDriver* cam_;
    core::IStorageDriver* storage_;
    core::ITimeSource* time_;
    Stats stats_;
    core::CameraParam last_param_;
    bool param_valid_;
};

}  // namespace bk::services

#endif  // BK_SERVICES_CAMERA_SERVICE_HPP
