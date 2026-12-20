#include "ota_service.hpp"

#include <cstring>

#include "../config/storage_layout.hpp"
#include "../utils/crc.hpp"

namespace bk::services {

void OtaService::reset_session() noexcept {
    std::memset(&status_, 0, sizeof(status_));
    status_.state = core::OtaState::Idle;
    std::memset(hdr_buf_, 0xFF, sizeof(hdr_buf_));
    std::memset(hdr_mask_, 0, sizeof(hdr_mask_));
    erased_end_ = 0u;
}

void OtaService::init(core::IFlashBackend* flash,
                      OtaPendingCallback pending_cb,
                      void* pending_ctx) noexcept {
    flash_ = flash;
    pending_cb_ = pending_cb;
    pending_ctx_ = pending_ctx;
    reset_session();
}

core::RpcStatus OtaService::validate_header(
    const uint8_t raw_hdr[core::kRblHeaderSize],
    core::RblHeader* out) noexcept {
    if (raw_hdr == nullptr) {
        return core::RpcStatus::BadArg;
    }
    core::RblHeader h;
    std::memcpy(&h, raw_hdr, sizeof(h));
    if (h.magic[0] != 'R' || h.magic[1] != 'B' || h.magic[2] != 'L' ||
        h.magic[3] != '\0') {
        return core::RpcStatus::BadVer;
    }
    const uint32_t calc_crc = utils::crc32(raw_hdr, 0x5Cu);
    if (calc_crc != h.hdr_crc) {
        return core::RpcStatus::BadCrc;
    }
    /* Must pass stock bootloader gate: (algo & 0x0F) != 0. Only gzip +
     * plaintext/PKCS7 (0x0101) is supported here. */
    if (h.algo != core::kRblAlgoGzipPlain) {
        return core::RpcStatus::Unsupported;
    }
    if (h.part_name[0] != 'a' || h.part_name[1] != 'p' ||
        h.part_name[2] != 'p' || h.part_name[3] != '\0') {
        return core::RpcStatus::BadArg;
    }
    if (h.size_raw == 0u || h.size_raw > config::kAppLogicMaxSize) {
        return core::RpcStatus::BadLen;
    }
    if (h.size_pkg == 0u ||
        h.size_pkg > (config::kOtaDlSize - core::kRblHeaderSize)) {
        return core::RpcStatus::BadLen;
    }
    /* PKCS7 block alignment for stock bootloader EOF unpad. */
    if ((h.size_pkg & 0x0Fu) != 0u) {
        return core::RpcStatus::BadLen;
    }
    if (out != nullptr) {
        *out = h;
    }
    return core::RpcStatus::Ok;
}

core::RpcStatus OtaService::begin(uint32_t total_len,
                                  const uint8_t* sha256_opt) noexcept {
    if (total_len <= core::kRblHeaderSize ||
        total_len > config::kOtaDlSize) {
        status_.last_err = 1u;
        return core::RpcStatus::OtaTooLarge;
    }
    if (flash_ == nullptr) {
        status_.last_err = 2u;
        return core::RpcStatus::BadArg;
    }

    reset_session();

    const uint32_t aligned_len =
        (total_len + config::kFlashSectorSize - 1u) &
        ~(config::kFlashSectorSize - 1u);
    for (uint32_t addr = config::kOtaDlBase;
         addr < config::kOtaDlBase + aligned_len;
         addr += config::kFlashSectorSize) {
        if (flash_->erase_sector(addr) != core::RpcStatus::Ok) {
            status_.state = core::OtaState::Error;
            status_.last_err = 2u;
            return core::RpcStatus::OtaVerify;
        }
    }

    erased_end_ = config::kOtaDlBase + aligned_len;
    status_.total_len = total_len;
    status_.state = core::OtaState::Receiving;
    if (sha256_opt != nullptr) {
        std::memcpy(status_.expected_sha256, sha256_opt, 32u);
        status_.has_sha256 = 1u;
    }
    return core::RpcStatus::Ok;
}

core::RpcStatus OtaService::write_chunk(uint32_t offset,
                                        const uint8_t* data,
                                        uint16_t len) noexcept {
    if (status_.state != core::OtaState::Receiving) {
        return core::RpcStatus::BadArg;
    }
    if (data == nullptr || len == 0u) {
        return core::RpcStatus::BadArg;
    }
    if (offset >= status_.total_len ||
        static_cast<uint32_t>(len) > (status_.total_len - offset)) {
        return core::RpcStatus::BadLen;
    }

    uint32_t cur_off = offset;
    const uint8_t* cur_ptr = data;
    uint32_t rem = len;

    /* Hold bytes [0..95] (RBL header) in RAM until atomic commit. */
    if (cur_off < core::kRblHeaderSize) {
        uint32_t hdr_take = core::kRblHeaderSize - cur_off;
        if (hdr_take > rem) {
            hdr_take = rem;
        }
        std::memcpy(hdr_buf_ + cur_off, cur_ptr, hdr_take);
        std::memset(hdr_mask_ + cur_off, 1, hdr_take);
        cur_off += hdr_take;
        cur_ptr += hdr_take;
        rem -= hdr_take;
    }

    /* Write payload bytes [96..] straight to the raw download partition. */
    if (rem > 0u) {
        const uint32_t dst = config::kOtaDlBase + cur_off;
        if (dst + rem > erased_end_) {
            status_.last_err = 3u;
            return core::RpcStatus::OtaTooLarge;
        }
        if (flash_ == nullptr ||
            flash_->write(dst, cur_ptr, rem) != core::RpcStatus::Ok) {
            status_.state = core::OtaState::Error;
            status_.last_err = 3u;
            return core::RpcStatus::OtaVerify;
        }
    }

    if (offset + len > status_.bytes_written) {
        status_.bytes_written = offset + len;
    }
    return core::RpcStatus::Ok;
}

core::RpcStatus OtaService::commit(char out_ver[24]) noexcept {
    if (status_.state != core::OtaState::Receiving) {
        return core::RpcStatus::BadArg;
    }
    if (flash_ == nullptr) {
        return core::RpcStatus::BadArg;
    }
    for (size_t i = 0; i < core::kRblHeaderSize; ++i) {
        if (hdr_mask_[i] == 0u) {
            status_.last_err = 4u;
            return core::RpcStatus::OtaVerify;
        }
    }
    core::RblHeader hdr;
    if (validate_header(hdr_buf_, &hdr) != core::RpcStatus::Ok) {
        status_.last_err = 5u;
        return core::RpcStatus::OtaVerify;
    }
    if ((static_cast<uint64_t>(core::kRblHeaderSize) + hdr.size_pkg) !=
            status_.total_len ||
        status_.bytes_written < status_.total_len) {
        status_.last_err = 6u;
        return core::RpcStatus::OtaVerify;
    }

    /* Stream-verify pkg_crc (and optional full-package SHA-256) directly
     * from flash payload [0x60 .. 0x60 + size_pkg). */
    uint32_t crc = utils::kCrc32Init;
    utils::Sha256Ctx sha_ctx;
    if (status_.has_sha256 != 0u) {
        utils::sha256_init(sha_ctx);
        utils::sha256_update(sha_ctx, hdr_buf_, core::kRblHeaderSize);
    }

    uint32_t pos = 0u;
    uint32_t remaining = hdr.size_pkg;
    while (remaining > 0u) {
        const uint32_t step =
            (remaining > sizeof(io_buf_)) ? static_cast<uint32_t>(sizeof(io_buf_))
                                          : remaining;
        if (flash_->read(config::kOtaDlBase + core::kRblHeaderSize + pos,
                         io_buf_, step) != core::RpcStatus::Ok) {
            status_.last_err = 7u;
            return core::RpcStatus::OtaVerify;
        }
        crc = utils::crc32_update(crc, io_buf_, step);
        if (status_.has_sha256 != 0u) {
            utils::sha256_update(sha_ctx, io_buf_, step);
        }
        pos += step;
        remaining -= step;
    }
    crc = utils::crc32_finalize(crc);
    if (crc != hdr.pkg_crc) {
        status_.state = core::OtaState::Error;
        status_.last_err = 8u;
        return core::RpcStatus::OtaVerify;
    }
    if (status_.has_sha256 != 0u) {
        uint8_t digest[32];
        utils::sha256_final(sha_ctx, digest);
        if (std::memcmp(digest, status_.expected_sha256, 32u) != 0) {
            status_.state = core::OtaState::Error;
            status_.last_err = 11u;
            return core::RpcStatus::OtaVerify;
        }
    }

    /* Atomic activation: write the 96 B RBL header LAST and verify readback. */
    if (flash_->write(config::kOtaDlBase, hdr_buf_,
                      static_cast<uint32_t>(core::kRblHeaderSize)) !=
        core::RpcStatus::Ok) {
        status_.state = core::OtaState::Error;
        status_.last_err = 9u;
        return core::RpcStatus::OtaVerify;
    }
    uint8_t verify_hdr[core::kRblHeaderSize];
    if (flash_->read(config::kOtaDlBase, verify_hdr,
                     static_cast<uint32_t>(core::kRblHeaderSize)) !=
            core::RpcStatus::Ok ||
        std::memcmp(verify_hdr, hdr_buf_, core::kRblHeaderSize) != 0) {
        status_.state = core::OtaState::Error;
        status_.last_err = 10u;
        return core::RpcStatus::OtaVerify;
    }

    std::memcpy(status_.pending_ver, hdr.fw_ver, 24u);
    status_.pending_ver[23] = '\0';
    if (out_ver != nullptr) {
        std::memcpy(out_ver, status_.pending_ver, 24u);
    }
    status_.state = core::OtaState::Verified;
    status_.last_err = 0u;
    if (pending_cb_ != nullptr) {
        (void)pending_cb_(pending_ctx_, status_.pending_ver);
    }
    return core::RpcStatus::Ok;
}

core::RpcStatus OtaService::abort() noexcept {
    /* Ensure the download header sector cannot trigger a bootloader upgrade. */
    if (flash_ != nullptr &&
        erased_end_ >= config::kOtaDlBase + config::kFlashSectorSize) {
        (void)flash_->erase_sector(config::kOtaDlBase);
    }
    reset_session();
    return core::RpcStatus::Ok;
}

void OtaService::get_status(core::OtaStatus& out) const noexcept {
    out = status_;
}

core::RpcStatus OtaService::install_from_storage(core::IStorageDriver& storage,
                                                 const char* path,
                                                 char out_ver[24]) noexcept {
    if (flash_ == nullptr || path == nullptr) {
        return core::RpcStatus::BadArg;
    }
    if (!storage.is_mounted()) {
        return core::RpcStatus::NoCard;
    }
    uint32_t total = 0u;
    core::RpcStatus rc = storage.file_size(path, total);
    if (rc != core::RpcStatus::Ok) {
        return rc;
    }
    rc = begin(total, nullptr);
    if (rc != core::RpcStatus::Ok) {
        return rc;
    }

    uint32_t offset = 0u;
    while (offset < total) {
        const uint32_t remain = total - offset;
        const uint32_t step =
            (remain > sizeof(io_buf_)) ? static_cast<uint32_t>(sizeof(io_buf_))
                                       : remain;
        size_t got = 0u;
        rc = storage.read_file(path, offset, io_buf_, step, got);
        if (rc != core::RpcStatus::Ok || got == 0u || got > step) {
            (void)abort();
            return (rc != core::RpcStatus::Ok) ? rc : core::RpcStatus::Fs;
        }
        rc = write_chunk(offset, io_buf_, static_cast<uint16_t>(got));
        if (rc != core::RpcStatus::Ok) {
            (void)abort();
            return rc;
        }
        offset += static_cast<uint32_t>(got);
    }
    return commit(out_ver);
}

}  // namespace bk::services
