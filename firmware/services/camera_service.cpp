#include "camera_service.hpp"

#include <cstdio>
#include <cstring>

#include "../utils/crc.hpp"

namespace bk::services {

void CameraService::init(core::ICameraDriver* cam,
                         core::IStorageDriver* storage,
                         core::ITimeSource* time) noexcept {
    cam_ = cam;
    storage_ = storage;
    time_ = time;
    std::memset(&stats_, 0, sizeof(stats_));
    std::memset(&last_param_, 0, sizeof(last_param_));
    param_valid_ = false;
}

core::RpcStatus CameraService::probe(core::CameraInfo& info) noexcept {
    if (cam_ == nullptr) {
        return core::RpcStatus::BadArg;
    }
    return cam_->probe(info);
}

core::RpcStatus CameraService::capture(const uint8_t*& out_data,
                                       uint32_t& out_len,
                                       core::CaptureMeta* out_meta) noexcept {
    if (cam_ == nullptr) {
        return core::RpcStatus::BadArg;
    }
    const uint8_t* data = nullptr;
    uint32_t len = 0u;
    core::CaptureMeta meta{};
    const core::RpcStatus rc = cam_->capture(data, len, meta);
    if (rc != core::RpcStatus::Ok) {
        ++stats_.capture_errors;
        return rc;
    }
    if (data == nullptr || len == 0u) {
        ++stats_.capture_errors;
        return core::RpcStatus::CamCapture;
    }
    meta.size_bytes = len;
    meta.crc32 = utils::crc32(data, len);
    if (time_ != nullptr) {
        meta.timestamp_ms = time_->now_ms();
    }
    out_data = data;
    out_len = len;
    if (out_meta != nullptr) {
        *out_meta = meta;
    }
    ++stats_.captures;
    return core::RpcStatus::Ok;
}

core::RpcStatus CameraService::capture_to_sd(
    const char* filename, core::CaptureMeta* out_meta) noexcept {
    if (cam_ == nullptr) {
        return core::RpcStatus::BadArg;
    }
    if (storage_ == nullptr || !storage_->is_mounted()) {
        return core::RpcStatus::NoCard;
    }

    char path[64];
    std::memset(path, 0, sizeof(path));
    if (filename == nullptr || filename[0] == '\0') {
        const int n = std::snprintf(
            path, sizeof(path), "/DCIM/CAP%04u.JPG",
            static_cast<unsigned>(stats_.captures + 1u));
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(path)) {
            return core::RpcStatus::BadArg;
        }
    } else {
        const size_t n = std::strlen(filename);
        if (n >= sizeof(path)) {
            return core::RpcStatus::BadLen;
        }
        std::memcpy(path, filename, n + 1u);
    }

    const uint8_t* data = nullptr;
    uint32_t len = 0u;
    core::CaptureMeta meta{};
    core::RpcStatus rc = capture(data, len, &meta);
    if (rc != core::RpcStatus::Ok) {
        return rc;
    }
    std::memcpy(meta.path, path, sizeof(meta.path));

    rc = storage_->write_file(path, data, len);
    if (rc != core::RpcStatus::Ok) {
        ++stats_.sd_write_errors;
        return rc;
    }
    ++stats_.sd_writes;
    if (out_meta != nullptr) {
        *out_meta = meta;
    }
    return core::RpcStatus::Ok;
}

core::RpcStatus CameraService::bus_reset() noexcept {
    if (cam_ == nullptr) {
        return core::RpcStatus::BadArg;
    }
    const core::RpcStatus rc = cam_->bus_reset();
    if (rc == core::RpcStatus::Ok) {
        ++stats_.bus_resets;
    }
    return rc;
}

core::RpcStatus CameraService::set_param(
    const core::CameraParam& param) noexcept {
    if (cam_ == nullptr) {
        return core::RpcStatus::BadArg;
    }
    const core::RpcStatus rc = cam_->set_param(param);
    if (rc == core::RpcStatus::Ok) {
        last_param_ = param;
        param_valid_ = true;
        ++stats_.param_updates;
    }
    return rc;
}

}  // namespace bk::services
