#ifndef BK_SERVICES_OTA_SERVICE_HPP
#define BK_SERVICES_OTA_SERVICE_HPP

#include <cstddef>
#include <cstdint>

#include "../core/interfaces.hpp"
#include "../core/types.hpp"

namespace bk::services {

/* Optional activation hook invoked after a successful atomic commit. */
using OtaPendingCallback = core::RpcStatus (*)(void* ctx, const char* version);

/* Streaming RBL (algo=0x0101) OTA into the download partition.
 * The 96 B RBL header is held in RAM and written LAST during commit(), only
 * after the flash payload readback passes pkg_crc (and optional SHA-256). */
class OtaService {
   public:
    constexpr OtaService() noexcept
        : flash_(nullptr),
          pending_cb_(nullptr),
          pending_ctx_(nullptr),
          status_{},
          erased_end_(0u),
          hdr_buf_{},
          hdr_mask_{},
          io_buf_{} {}

    void init(core::IFlashBackend* flash,
              OtaPendingCallback pending_cb = nullptr,
              void* pending_ctx = nullptr) noexcept;

    core::RpcStatus begin(uint32_t total_len,
                          const uint8_t* sha256_opt = nullptr) noexcept;
    core::RpcStatus write_chunk(uint32_t offset, const uint8_t* data,
                                uint16_t len) noexcept;
    core::RpcStatus commit(char out_ver[24]) noexcept;
    core::RpcStatus abort() noexcept;
    void get_status(core::OtaStatus& out) const noexcept;
    const core::OtaStatus& status() const noexcept { return status_; }

    /* Streams an RBL file from TF storage in 512 B chunks through the exact
     * same begin -> write_chunk -> commit pipeline. */
    core::RpcStatus install_from_storage(core::IStorageDriver& storage,
                                         const char* path,
                                         char out_ver[24]) noexcept;

    static core::RpcStatus validate_header(
        const uint8_t raw_hdr[core::kRblHeaderSize],
        core::RblHeader* out) noexcept;

   private:
    void reset_session() noexcept;

    core::IFlashBackend* flash_;
    OtaPendingCallback pending_cb_;
    void* pending_ctx_;
    core::OtaStatus status_;
    uint32_t erased_end_;
    uint8_t hdr_buf_[core::kRblHeaderSize];
    uint8_t hdr_mask_[core::kRblHeaderSize];
    uint8_t io_buf_[512];
};

}  // namespace bk::services

#endif  // BK_SERVICES_OTA_SERVICE_HPP
