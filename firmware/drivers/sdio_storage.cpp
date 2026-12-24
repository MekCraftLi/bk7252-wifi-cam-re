#include "drivers/sdio_storage.hpp"

#include <cstring>

#include "config/board_config.hpp"
#include "drivers/fat32_fs.hpp"

#ifndef BK_HOST_TEST
extern "C" {
#include "include.h"
#include "diskio.h"
/* Avoid including sd_card_types.h in C++ because it has a field named `class`. */
typedef struct {
    uint32_t card_version;
    uint32_t card_type;
    uint32_t card_class;
    uint32_t relative_card_addr;
} bk_sd_card_info_abi_t;

bk_err_t bk_sdio_host_driver_init(void);
bk_err_t bk_sd_card_init(void);
bk_err_t bk_sd_card_deinit(void);
bk_err_t bk_sd_card_read_blocks(uint8_t* data, uint32_t block_addr,
                                uint32_t block_num);
bk_err_t bk_sd_card_write_blocks(const uint8_t* data, uint32_t block_addr,
                                 uint32_t block_num);
bk_err_t bk_sd_card_rw_sync(void);
bk_err_t bk_sd_card_get_card_info(bk_sd_card_info_abi_t* card_info);
uint32_t bk_sd_card_get_card_size(void);
}
#endif

namespace bk::drivers {

namespace {

Fat32Fs s_fs;

#ifndef BK_HOST_TEST
bool sd_read_block(uint32_t lba, uint8_t* buf512, void*) {
    return bk_sd_card_read_blocks(buf512, lba, 1u) == BK_OK;
}

bool sd_write_block(uint32_t lba, const uint8_t* buf512, void*) {
    return bk_sd_card_write_blocks(buf512, lba, 1u) == BK_OK;
}

void sd_sync(void*) { (void)bk_sd_card_rw_sync(); }
#endif

}  // namespace

}  // namespace bk::drivers

#ifndef BK_HOST_TEST
extern "C" {
DSTATUS disk_initialize(uint8) {
    return (bk_sd_card_init() == BK_OK) ? RES_OK : STA_NOINIT;
}
DSTATUS disk_status(uint8) { return RES_OK; }
DRESULT disk_read(uint8, uint8* buff, uint32 sector, uint32 count) {
    return (bk_sd_card_read_blocks(buff, sector, count) == BK_OK) ? RES_OK
                                                                  : RES_ERROR;
}
DRESULT disk_write(uint8, const uint8* buff, uint32 sector, uint32 count) {
    return (bk_sd_card_write_blocks(buff, sector, count) == BK_OK) ? RES_OK
                                                                  : RES_ERROR;
}
DRESULT disk_ioctl(uint8, uint8 cmd, void* buff) {
    if (cmd == 0u /* CTRL_SYNC */) {
        return (bk_sd_card_rw_sync() == BK_OK) ? RES_OK : RES_ERROR;
    }
    if (cmd == 1u /* GET_SECTOR_COUNT */ && buff) {
        *static_cast<uint32*>(buff) = bk_sd_card_get_card_size();
        return RES_OK;
    }
    return RES_PARERR;
}
}
#endif

namespace bk::drivers {

core::RpcStatus SdioStorageDriver::mount() {
#ifndef BK_HOST_TEST
    mounted_ = false;
    suspended_ = false;
    total_kb_ = 0u;
    free_kb_ = 0u;

    if (active_) {
        (void)bk_sd_card_deinit();
        active_ = false;
    }

    if (!host_driver_inited_) {
        bk_err_t drv_rc = bk_sdio_host_driver_init();
        if (drv_rc != BK_OK) {
            bk_printf("[sd] host_driver_init failed rc=%d\r\n",
                      static_cast<int>(drv_rc));
            return core::RpcStatus::NoCard;
        }
        host_driver_inited_ = true;
    }

    bk_err_t rc = bk_sd_card_init();
    if (rc != BK_OK) {
        (void)bk_sd_card_deinit();
        bk_printf("[sd] card_init failed rc=%d\r\n", static_cast<int>(rc));
        return core::RpcStatus::NoCard;
    }

    uint32_t sectors = bk_sd_card_get_card_size();
    total_kb_ = sectors / 2u;
    bk_printf("[sd] card_init ok sectors=%lu (%lu KiB)\r\n",
              static_cast<unsigned long>(sectors),
              static_cast<unsigned long>(total_kb_));

    s_fs.bind(sd_read_block, sd_write_block, sd_sync, nullptr);
    core::RpcStatus st = s_fs.mount();
    if (st != core::RpcStatus::Ok) {
        (void)bk_sd_card_deinit();
        bk_printf("[sd] fat32 mount failed st=%u\r\n",
                  static_cast<unsigned>(st));
        return st;
    }
    free_kb_ = static_cast<uint32_t>(s_fs.free_bytes() / 1024u);
    active_ = true;
    mounted_ = true;
    return core::RpcStatus::Ok;
#else
    return core::RpcStatus::NoCard;
#endif
}

void SdioStorageDriver::suspend_for_sleep() noexcept {
#ifndef BK_HOST_TEST
    if (active_) {
        (void)bk_sd_card_deinit();
        active_ = false;
        if (mounted_) {
            suspended_ = true;
        }
    }
#endif
}

core::RpcStatus SdioStorageDriver::ensure_active() {
#ifndef BK_HOST_TEST
    if (!mounted_) {
        return core::RpcStatus::NoCard;
    }
    if (active_ && !suspended_) {
        return core::RpcStatus::Ok;
    }
    return mount();
#else
    return mounted_ ? core::RpcStatus::Ok : core::RpcStatus::NoCard;
#endif
}

core::RpcStatus SdioStorageDriver::info(core::SdInfo& out) {
    out = core::SdInfo{};
    core::RpcStatus act = ensure_active();
    if (act != core::RpcStatus::Ok) {
        return act;
    }
    out.mounted = mounted_ ? 1 : 0;
#ifndef BK_HOST_TEST
    if (mounted_) {
        bk_sd_card_info_abi_t ci{};
        if (bk_sd_card_get_card_info(&ci) == BK_OK) {
            out.card_type = static_cast<uint8_t>(ci.card_type & 0xFFu);
        }
        uint64_t cap = static_cast<uint64_t>(total_kb_) * 1024u;
        uint64_t fr = s_fs.free_bytes();
        out.capacity_bytes =
            (cap > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(cap);
        out.free_bytes =
            (fr > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(fr);
    }
#endif
    return mounted_ ? core::RpcStatus::Ok : core::RpcStatus::NoCard;
}

core::RpcStatus SdioStorageDriver::list(const char* dir,
                                        core::SdFileEntry* out,
                                        size_t max_entries, size_t& out_count) {
    out_count = 0u;
    core::RpcStatus act = ensure_active();
    if (act != core::RpcStatus::Ok) return act;
    return s_fs.list(dir, out, max_entries, out_count);
}

core::RpcStatus SdioStorageDriver::file_size(const char* path,
                                             uint32_t& out_size) {
    out_size = 0u;
    core::RpcStatus act = ensure_active();
    if (act != core::RpcStatus::Ok) return act;
    return s_fs.file_size(path, out_size);
}

core::RpcStatus SdioStorageDriver::read_file(const char* path, uint32_t offset,
                                             uint8_t* out, size_t len,
                                             size_t& out_read) {
    out_read = 0u;
    core::RpcStatus act = ensure_active();
    if (act != core::RpcStatus::Ok) return act;
    return s_fs.read_file(path, offset, out, len, out_read);
}

core::RpcStatus SdioStorageDriver::write_file(const char* path,
                                              const uint8_t* data, size_t len) {
    core::RpcStatus act = ensure_active();
    if (act != core::RpcStatus::Ok) return act;
    core::RpcStatus st = s_fs.write_file(path, data, len);
    if (st == core::RpcStatus::Ok) {
        free_kb_ = static_cast<uint32_t>(s_fs.free_bytes() / 1024u);
    }
    return st;
}

core::RpcStatus SdioStorageDriver::delete_file(const char* path) {
    core::RpcStatus act = ensure_active();
    if (act != core::RpcStatus::Ok) return act;
    core::RpcStatus st = s_fs.delete_file(path);
    if (st == core::RpcStatus::Ok) {
        free_kb_ = static_cast<uint32_t>(s_fs.free_bytes() / 1024u);
    }
    return st;
}

}  // namespace bk::drivers
