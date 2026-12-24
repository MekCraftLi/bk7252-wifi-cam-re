#ifndef BK_DRIVERS_FAT32_FS_HPP
#define BK_DRIVERS_FAT32_FS_HPP

#include <cstddef>
#include <cstdint>

#include "core/status.hpp"
#include "core/types.hpp"

namespace bk::drivers {

/**
 * Minimal, zero-heap, host-testable FAT32 filesystem adapter.
 *
 * Uses a caller-supplied 512-byte sector read/write interface so unit tests can
 * exercise MBR/BPB parsing, directory traversal, reads, writes, and deletes
 * directly against an in-memory disk image without FreeRTOS or SDIO hardware.
 */
class Fat32Fs {
   public:
    using ReadBlockFn = bool (*)(uint32_t lba, uint8_t* buf512, void* ctx);
    using WriteBlockFn = bool (*)(uint32_t lba, const uint8_t* buf512, void* ctx);
    using SyncFn = void (*)(void* ctx);

    constexpr Fat32Fs() noexcept = default;

    void bind(ReadBlockFn rd, WriteBlockFn wr, SyncFn sync, void* ctx) noexcept;

    core::RpcStatus mount();
    bool is_mounted() const noexcept { return mounted_; }

    uint64_t total_bytes() const noexcept { return total_bytes_; }
    uint64_t free_bytes() const noexcept { return free_bytes_; }

    core::RpcStatus list(const char* dir, core::SdFileEntry* out,
                         size_t max_entries, size_t& out_count);
    core::RpcStatus file_size(const char* path, uint32_t& out_size);
    core::RpcStatus read_file(const char* path, uint32_t offset, uint8_t* out,
                              size_t len, size_t& out_read);
    core::RpcStatus write_file(const char* path, const uint8_t* data,
                               size_t len);
    core::RpcStatus delete_file(const char* path);

   private:
    struct DirLoc {
        uint32_t dir_cluster;
        uint32_t lba;
        uint16_t offset;
        uint32_t first_cluster;
        uint32_t size;
        uint8_t attr;
    };

    uint32_t cluster_to_lba(uint32_t cluster) const noexcept;
    bool read_sector(uint32_t lba);
    bool write_sector(uint32_t lba);
    bool fat_get_checked(uint32_t cluster, uint32_t& out_next);
    bool fat_set(uint32_t cluster, uint32_t value);
    uint32_t alloc_cluster(uint32_t prev_cluster);
    void free_chain(uint32_t start_cluster);
    void update_fsinfo(int32_t delta_clusters);

    bool find_entry_in_dir(uint32_t dir_cluster, const char* sfn11, DirLoc& out);
    bool find_free_slot_in_dir(uint32_t dir_cluster, uint32_t& out_lba,
                               uint16_t& out_off);
    bool resolve_parent(const char* path, uint32_t& out_parent_cluster,
                        char out_leaf_sfn11[11], bool create_dirs);
    bool resolve_path(const char* path, DirLoc& out);

    ReadBlockFn read_fn_ = nullptr;
    WriteBlockFn write_fn_ = nullptr;
    SyncFn sync_fn_ = nullptr;
    void* ctx_ = nullptr;

    bool mounted_ = false;
    uint32_t part_lba_ = 0u;
    uint32_t fat_lba_ = 0u;
    uint32_t fat_sectors_ = 0u;
    uint32_t num_fats_ = 0u;
    uint32_t data_lba_ = 0u;
    uint32_t sec_per_clus_ = 0u;
    uint32_t root_cluster_ = 0u;
    uint32_t total_clusters_ = 0u;
    uint32_t fsinfo_lba_ = 0u;
    uint32_t free_clusters_ = 0xFFFFFFFFu;
    uint32_t next_free_hint_ = 2u;
    uint64_t total_bytes_ = 0u;
    uint64_t free_bytes_ = 0u;

    uint8_t sec_[512]{};
};

}  // namespace bk::drivers

#endif  // BK_DRIVERS_FAT32_FS_HPP
