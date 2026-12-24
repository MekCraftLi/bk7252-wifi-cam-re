#include "drivers/fat32_fs.hpp"

#include <cstring>

#include "utils/byte_order.hpp"

namespace bk::drivers {

namespace {

constexpr uint8_t kAttrReadOnly = 0x01u;
constexpr uint8_t kAttrHidden = 0x02u;
constexpr uint8_t kAttrSystem = 0x04u;
constexpr uint8_t kAttrVolumeId = 0x08u;
constexpr uint8_t kAttrDirectory = 0x10u;
constexpr uint8_t kAttrArchive = 0x20u;
constexpr uint8_t kAttrLfn = 0x0Fu;

constexpr uint32_t kFatEocMin = 0x0FFFFFF8u;
constexpr uint32_t kFatEoc = 0x0FFFFFFFu;
constexpr uint32_t kFatMask = 0x0FFFFFFFu;

char to_upper_ascii(char c) noexcept {
    if (c >= 'a' && c <= 'z') return static_cast<char>(c - ('a' - 'A'));
    return c;
}

bool to_sfn11(const char* name, size_t len, char out[11]) noexcept {
    std::memset(out, ' ', 11);
    if (len == 0u) return false;

    /* Find last dot for extension. */
    size_t dot = len;
    for (size_t i = 0; i < len; ++i) {
        if (name[i] == '.') dot = i;
    }

    size_t base_len = dot;
    if (base_len == 0u || base_len > 8u) return false;
    for (size_t i = 0; i < base_len; ++i) {
        char c = name[i];
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
        out[i] = to_upper_ascii(c);
    }
    if (dot < len) {
        size_t ext_len = len - dot - 1u;
        if (ext_len > 3u) ext_len = 3u;
        for (size_t i = 0; i < ext_len; ++i) {
            out[8u + i] = to_upper_ascii(name[dot + 1u + i]);
        }
    }
    return true;
}

void sfn11_to_cstr(const uint8_t* entry, char out[64]) noexcept {
    size_t pos = 0;
    size_t base_end = 8;
    while (base_end > 0 && entry[base_end - 1u] == ' ') --base_end;
    for (size_t i = 0; i < base_end && pos < 62u; ++i) {
        out[pos++] = static_cast<char>(entry[i]);
    }
    size_t ext_end = 3;
    while (ext_end > 0 && entry[8u + ext_end - 1u] == ' ') --ext_end;
    if (ext_end > 0 && pos < 62u) {
        out[pos++] = '.';
        for (size_t i = 0; i < ext_end && pos < 63u; ++i) {
            out[pos++] = static_cast<char>(entry[8u + i]);
        }
    }
    out[pos] = '\0';
}

void write_cluster_hi_lo(uint8_t* entry, uint32_t cluster) noexcept {
    utils::wr16_le(entry + 20, static_cast<uint16_t>((cluster >> 16) & 0xFFFFu));
    utils::wr16_le(entry + 26, static_cast<uint16_t>(cluster & 0xFFFFu));
}

uint32_t read_cluster_hi_lo(const uint8_t* entry) noexcept {
    uint32_t hi = utils::rd16_le(entry + 20);
    uint32_t lo = utils::rd16_le(entry + 26);
    return ((hi << 16) | lo) & kFatMask;
}

bool is_fat32_bpb(const uint8_t* sec) noexcept {
    if (sec[510] != 0x55u || sec[511] != 0xAAu) return false;
    uint16_t bps = utils::rd16_le(sec + 11);
    uint8_t spc = sec[13];
    uint16_t rsvd = utils::rd16_le(sec + 14);
    uint8_t nfats = sec[16];
    uint16_t root_ent = utils::rd16_le(sec + 17);
    uint16_t fat16_sz = utils::rd16_le(sec + 22);
    uint32_t fat32_sz = utils::rd32_le(sec + 36);
    return bps == 512u && spc != 0u && (spc & (spc - 1u)) == 0u &&
           rsvd != 0u && nfats >= 1u && root_ent == 0u && fat16_sz == 0u &&
           fat32_sz != 0u;
}

}  // namespace

void Fat32Fs::bind(ReadBlockFn rd, WriteBlockFn wr, SyncFn sync,
                   void* ctx) noexcept {
    read_fn_ = rd;
    write_fn_ = wr;
    sync_fn_ = sync;
    ctx_ = ctx;
}

uint32_t Fat32Fs::cluster_to_lba(uint32_t cluster) const noexcept {
    return data_lba_ + (cluster - 2u) * sec_per_clus_;
}

bool Fat32Fs::read_sector(uint32_t lba) {
    if (!read_fn_) return false;
    return read_fn_(lba, sec_, ctx_);
}

bool Fat32Fs::write_sector(uint32_t lba) {
    if (!write_fn_) return false;
    return write_fn_(lba, sec_, ctx_);
}

core::RpcStatus Fat32Fs::mount() {
    mounted_ = false;
    total_bytes_ = 0u;
    free_bytes_ = 0u;
    free_clusters_ = 0xFFFFFFFFu;
    if (!read_fn_) return core::RpcStatus::Fs;

    if (!read_sector(0u)) return core::RpcStatus::Fs;

    uint32_t vbr_lba = 0u;
    if (!is_fat32_bpb(sec_)) {
        if (sec_[510] != 0x55u || sec_[511] != 0xAAu) {
            return core::RpcStatus::Fs;
        }
        bool found = false;
        for (int i = 0; i < 4; ++i) {
            const uint8_t* p = sec_ + 446 + (i * 16);
            uint8_t type = p[4];
            uint32_t lba = utils::rd32_le(p + 8);
            if ((type == 0x0Bu || type == 0x0Cu) && lba != 0u) {
                vbr_lba = lba;
                found = true;
                break;
            }
        }
        if (!found) {
            /* Fallback: try first non-zero partition entry. */
            for (int i = 0; i < 4; ++i) {
                const uint8_t* p = sec_ + 446 + (i * 16);
                uint32_t lba = utils::rd32_le(p + 8);
                if (p[4] != 0u && lba != 0u) {
                    vbr_lba = lba;
                    found = true;
                    break;
                }
            }
        }
        if (!found || !read_sector(vbr_lba) || !is_fat32_bpb(sec_)) {
            return core::RpcStatus::Fs;
        }
    }

    part_lba_ = vbr_lba;
    sec_per_clus_ = sec_[13];
    uint32_t rsvd = utils::rd16_le(sec_ + 14);
    num_fats_ = sec_[16];
    uint32_t total_sec = utils::rd32_le(sec_ + 32);
    fat_sectors_ = utils::rd32_le(sec_ + 36);
    root_cluster_ = utils::rd32_le(sec_ + 44) & kFatMask;
    uint16_t fsinfo_sec = utils::rd16_le(sec_ + 48);

    fat_lba_ = part_lba_ + rsvd;
    data_lba_ = fat_lba_ + num_fats_ * fat_sectors_;
    if (total_sec <= rsvd + num_fats_ * fat_sectors_ || root_cluster_ < 2u) {
        return core::RpcStatus::Fs;
    }
    uint32_t data_sectors = total_sec - (rsvd + num_fats_ * fat_sectors_);
    total_clusters_ = data_sectors / sec_per_clus_;
    total_bytes_ = static_cast<uint64_t>(total_clusters_) * sec_per_clus_ * 512u;

    fsinfo_lba_ = (fsinfo_sec != 0u) ? (part_lba_ + fsinfo_sec) : 0u;
    if (fsinfo_lba_ != 0u && read_sector(fsinfo_lba_)) {
        uint32_t sig1 = utils::rd32_le(sec_ + 0);
        uint32_t sig2 = utils::rd32_le(sec_ + 484);
        uint32_t trail = utils::rd32_le(sec_ + 508);
        if (sig1 == 0x41615252u && sig2 == 0x61417272u && trail == 0xAA550000u) {
            uint32_t fc = utils::rd32_le(sec_ + 488);
            uint32_t nf = utils::rd32_le(sec_ + 492);
            if (fc != 0xFFFFFFFFu && fc <= total_clusters_) {
                free_clusters_ = fc;
                free_bytes_ = static_cast<uint64_t>(fc) * sec_per_clus_ * 512u;
            }
            if (nf >= 2u && nf < total_clusters_ + 2u) {
                next_free_hint_ = nf;
            }
        }
    }

    mounted_ = true;
    return core::RpcStatus::Ok;
}

bool Fat32Fs::fat_get_checked(uint32_t cluster, uint32_t& out_next) {
    out_next = kFatEoc;
    if (cluster < 2u || cluster >= total_clusters_ + 2u) return false;
    uint32_t off = cluster * 4u;
    uint32_t sec_lba = fat_lba_ + (off / 512u);
    if (!read_sector(sec_lba)) return false;
    out_next = utils::rd32_le(sec_ + (off % 512u)) & kFatMask;
    return true;
}

bool Fat32Fs::fat_set(uint32_t cluster, uint32_t value) {
    if (!write_fn_ || cluster < 2u || cluster >= total_clusters_ + 2u) {
        return false;
    }
    uint32_t off = cluster * 4u;
    uint32_t rel_sec = off / 512u;
    uint32_t in_sec = off % 512u;
    uint32_t sec_lba = fat_lba_ + rel_sec;
    if (!read_sector(sec_lba)) return false;
    uint32_t orig = utils::rd32_le(sec_ + in_sec);
    uint32_t updated = (orig & 0xF0000000u) | (value & kFatMask);
    utils::wr32_le(sec_ + in_sec, updated);
    for (uint32_t f = 0; f < num_fats_; ++f) {
        if (!write_sector(fat_lba_ + f * fat_sectors_ + rel_sec)) return false;
    }
    return true;
}

void Fat32Fs::update_fsinfo(int32_t delta_clusters) {
    if (free_clusters_ == 0xFFFFFFFFu) return;
    int64_t next = static_cast<int64_t>(free_clusters_) + delta_clusters;
    if (next < 0) next = 0;
    if (next > static_cast<int64_t>(total_clusters_)) {
        next = static_cast<int64_t>(total_clusters_);
    }
    free_clusters_ = static_cast<uint32_t>(next);
    free_bytes_ = static_cast<uint64_t>(free_clusters_) * sec_per_clus_ * 512u;
    if (fsinfo_lba_ != 0u && write_fn_ && read_sector(fsinfo_lba_)) {
        if (utils::rd32_le(sec_ + 0) == 0x41615252u &&
            utils::rd32_le(sec_ + 484) == 0x61417272u) {
            utils::wr32_le(sec_ + 488, free_clusters_);
            utils::wr32_le(sec_ + 492, next_free_hint_);
            (void)write_sector(fsinfo_lba_);
        }
    }
}

uint32_t Fat32Fs::alloc_cluster(uint32_t prev_cluster) {
    if (!write_fn_ || total_clusters_ == 0u) return 0u;
    uint32_t max_clus = total_clusters_ + 2u;
    uint32_t start = (next_free_hint_ >= 2u && next_free_hint_ < max_clus)
                         ? next_free_hint_
                         : 2u;
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        uint32_t c = (pass == 0u) ? start : 2u;
        uint32_t end = (pass == 0u) ? max_clus : start;
        while (c < end) {
            uint32_t rel_sec = (c * 4u) / 512u;
            if (!read_sector(fat_lba_ + rel_sec)) {
                return 0u;
            }
            for (uint32_t idx = c % 128u; idx < 128u && c < end; ++idx, ++c) {
                uint32_t val = utils::rd32_le(sec_ + idx * 4u) & kFatMask;
                if (val == 0u) {
                    if (!fat_set(c, kFatEoc)) return 0u;
                    if (prev_cluster >= 2u) {
                        if (!fat_set(prev_cluster, c)) {
                            (void)fat_set(c, 0u);
                            return 0u;
                        }
                    }
                    next_free_hint_ = (c + 1u < max_clus) ? (c + 1u) : 2u;
                    update_fsinfo(-1);
                    return c;
                }
            }
        }
    }
    return 0u;
}

void Fat32Fs::free_chain(uint32_t start_cluster) {
    uint32_t c = start_cluster & kFatMask;
    uint32_t freed = 0u;
    while (c >= 2u && c < total_clusters_ + 2u) {
        uint32_t next = kFatEoc;
        if (!fat_get_checked(c, next)) break;
        if (!fat_set(c, 0u)) break;
        ++freed;
        if (next >= kFatEocMin || next == 0u || next == c) break;
        c = next;
    }
    if (freed > 0u) update_fsinfo(static_cast<int32_t>(freed));
}

bool Fat32Fs::find_entry_in_dir(uint32_t dir_cluster, const char* sfn11,
                                DirLoc& out) {
    uint32_t clus = dir_cluster;
    while (clus >= 2u && clus < kFatEocMin) {
        uint32_t base_lba = cluster_to_lba(clus);
        for (uint32_t s = 0; s < sec_per_clus_; ++s) {
            uint32_t lba = base_lba + s;
            if (!read_sector(lba)) return false;
            for (uint16_t off = 0; off < 512u; off += 32u) {
                const uint8_t* e = sec_ + off;
                if (e[0] == 0x00u) return false;
                if (e[0] == 0xE5u) continue;
                uint8_t attr = e[11];
                if (attr == kAttrLfn || (attr & kAttrVolumeId) != 0u) continue;
                if (std::memcmp(e, sfn11, 11) == 0) {
                    out.dir_cluster = dir_cluster;
                    out.lba = lba;
                    out.offset = off;
                    out.first_cluster = read_cluster_hi_lo(e);
                    out.size = utils::rd32_le(e + 28);
                    out.attr = attr;
                    return true;
                }
            }
        }
        if (!fat_get_checked(clus, clus)) return false;
    }
    return false;
}

bool Fat32Fs::find_free_slot_in_dir(uint32_t dir_cluster, uint32_t& out_lba,
                                    uint16_t& out_off) {
    uint32_t clus = dir_cluster;
    uint32_t last_clus = dir_cluster;
    while (clus >= 2u && clus < kFatEocMin) {
        last_clus = clus;
        uint32_t base_lba = cluster_to_lba(clus);
        for (uint32_t s = 0; s < sec_per_clus_; ++s) {
            uint32_t lba = base_lba + s;
            if (!read_sector(lba)) return false;
            for (uint16_t off = 0; off < 512u; off += 32u) {
                if (sec_[off] == 0x00u || sec_[off] == 0xE5u) {
                    out_lba = lba;
                    out_off = off;
                    return true;
                }
            }
        }
        if (!fat_get_checked(clus, clus)) return false;
    }
    /* Grow directory by one zeroed cluster. */
    uint32_t nclus = alloc_cluster(last_clus);
    if (nclus == 0u) return false;
    std::memset(sec_, 0, sizeof(sec_));
    uint32_t base_lba = cluster_to_lba(nclus);
    for (uint32_t s = 0; s < sec_per_clus_; ++s) {
        if (!write_sector(base_lba + s)) return false;
    }
    out_lba = base_lba;
    out_off = 0u;
    return true;
}

bool Fat32Fs::resolve_parent(const char* path, uint32_t& out_parent_cluster,
                             char out_leaf_sfn11[11], bool create_dirs) {
    if (!path || !path[0]) return false;
    const char* p = path;
    while (*p == '/') ++p;
    if (!*p) return false;

    uint32_t cur = root_cluster_;
    for (;;) {
        const char* seg = p;
        while (*p && *p != '/') ++p;
        size_t seg_len = static_cast<size_t>(p - seg);
        while (*p == '/') ++p;

        char sfn[11];
        if (!to_sfn11(seg, seg_len, sfn)) return false;

        if (*p == '\0') {
            out_parent_cluster = cur;
            std::memcpy(out_leaf_sfn11, sfn, 11);
            return true;
        }

        DirLoc loc{};
        if (find_entry_in_dir(cur, sfn, loc)) {
            if ((loc.attr & kAttrDirectory) == 0u) return false;
            cur = loc.first_cluster;
            continue;
        }
        if (!create_dirs) return false;

        uint32_t dclus = alloc_cluster(0u);
        if (dclus == 0u) return false;
        uint32_t dbase = cluster_to_lba(dclus);
        std::memset(sec_, 0, sizeof(sec_));
        /* "." entry */
        std::memset(sec_, ' ', 11);
        sec_[0] = '.';
        sec_[11] = kAttrDirectory;
        write_cluster_hi_lo(sec_, dclus);
        /* ".." entry */
        std::memset(sec_ + 32, ' ', 11);
        sec_[32] = '.';
        sec_[33] = '.';
        sec_[32 + 11] = kAttrDirectory;
        write_cluster_hi_lo(sec_ + 32, (cur == root_cluster_) ? 0u : cur);
        if (!write_sector(dbase)) return false;
        std::memset(sec_, 0, sizeof(sec_));
        for (uint32_t s = 1; s < sec_per_clus_; ++s) {
            if (!write_sector(dbase + s)) return false;
        }

        uint32_t slot_lba = 0u;
        uint16_t slot_off = 0u;
        if (!find_free_slot_in_dir(cur, slot_lba, slot_off)) return false;
        if (!read_sector(slot_lba)) return false;
        uint8_t* e = sec_ + slot_off;
        std::memset(e, 0, 32);
        std::memcpy(e, sfn, 11);
        e[11] = kAttrDirectory;
        write_cluster_hi_lo(e, dclus);
        if (!write_sector(slot_lba)) return false;
        cur = dclus;
    }
}

bool Fat32Fs::resolve_path(const char* path, DirLoc& out) {
    uint32_t parent = 0u;
    char leaf[11];
    if (!resolve_parent(path, parent, leaf, false)) return false;
    return find_entry_in_dir(parent, leaf, out);
}

core::RpcStatus Fat32Fs::list(const char* dir, core::SdFileEntry* out,
                              size_t max_entries, size_t& out_count) {
    out_count = 0u;
    if (!mounted_) return core::RpcStatus::NoCard;
    if (!out || max_entries == 0u) return core::RpcStatus::Ok;

    uint32_t dir_clus = root_cluster_;
    if (dir && dir[0] != '\0' && !(dir[0] == '/' && dir[1] == '\0')) {
        DirLoc loc{};
        if (!resolve_path(dir, loc) || (loc.attr & kAttrDirectory) == 0u) {
            return core::RpcStatus::Fs;
        }
        dir_clus = loc.first_cluster;
    }

    uint32_t clus = dir_clus;
    while (clus >= 2u && clus < kFatEocMin && out_count < max_entries) {
        uint32_t base_lba = cluster_to_lba(clus);
        for (uint32_t s = 0; s < sec_per_clus_ && out_count < max_entries; ++s) {
            if (!read_sector(base_lba + s)) return core::RpcStatus::Fs;
            for (uint16_t off = 0; off < 512u && out_count < max_entries;
                 off += 32u) {
                const uint8_t* e = sec_ + off;
                if (e[0] == 0x00u) return core::RpcStatus::Ok;
                if (e[0] == 0xE5u) continue;
                uint8_t attr = e[11];
                if (attr == kAttrLfn || (attr & kAttrVolumeId) != 0u) continue;
                if (e[0] == '.') continue;
                core::SdFileEntry item{};
                sfn11_to_cstr(e, item.name);
                item.size = utils::rd32_le(e + 28);
                item.is_dir = ((attr & kAttrDirectory) != 0u) ? 1u : 0u;
                out[out_count++] = item;
            }
        }
        if (!fat_get_checked(clus, clus)) {
            return core::RpcStatus::Fs;
        }
    }
    return core::RpcStatus::Ok;
}

core::RpcStatus Fat32Fs::file_size(const char* path, uint32_t& out_size) {
    out_size = 0u;
    if (!mounted_) return core::RpcStatus::NoCard;
    DirLoc loc{};
    if (!resolve_path(path, loc) || (loc.attr & kAttrDirectory) != 0u) {
        return core::RpcStatus::Fs;
    }
    out_size = loc.size;
    return core::RpcStatus::Ok;
}

core::RpcStatus Fat32Fs::read_file(const char* path, uint32_t offset,
                                   uint8_t* out, size_t len, size_t& out_read) {
    out_read = 0u;
    if (!mounted_) return core::RpcStatus::NoCard;
    DirLoc loc{};
    if (!resolve_path(path, loc) || (loc.attr & kAttrDirectory) != 0u) {
        return core::RpcStatus::Fs;
    }
    if (offset >= loc.size || len == 0u) return core::RpcStatus::Ok;
    if (!out) return core::RpcStatus::BadLen;

    uint32_t remain = loc.size - offset;
    if (len > remain) len = remain;

    uint32_t clus_bytes = sec_per_clus_ * 512u;
    uint32_t skip_clus = offset / clus_bytes;
    uint32_t in_clus = offset % clus_bytes;
    uint32_t clus = loc.first_cluster;
    for (uint32_t i = 0; i < skip_clus; ++i) {
        if (clus < 2u || clus >= kFatEocMin) return core::RpcStatus::Fs;
        if (!fat_get_checked(clus, clus)) return core::RpcStatus::Fs;
    }

    size_t done = 0u;
    while (done < len) {
        if (clus < 2u || clus >= kFatEocMin) return core::RpcStatus::Fs;
        uint32_t sec_idx = in_clus / 512u;
        uint32_t sec_off = in_clus % 512u;
        while (sec_idx < sec_per_clus_ && done < len) {
            if (!read_sector(cluster_to_lba(clus) + sec_idx)) {
                return core::RpcStatus::Fs;
            }
            size_t avail = 512u - sec_off;
            size_t take = (len - done < avail) ? (len - done) : avail;
            std::memcpy(out + done, sec_ + sec_off, take);
            done += take;
            sec_off = 0u;
            ++sec_idx;
        }
        in_clus = 0u;
        if (done < len && !fat_get_checked(clus, clus)) {
            return core::RpcStatus::Fs;
        }
    }
    out_read = done;
    return core::RpcStatus::Ok;
}

core::RpcStatus Fat32Fs::write_file(const char* path, const uint8_t* data,
                                    size_t len) {
    if (!mounted_) return core::RpcStatus::NoCard;
    if (!write_fn_) return core::RpcStatus::Unsupported;
    if (len > 0u && !data) return core::RpcStatus::BadLen;

    uint32_t parent = 0u;
    char leaf[11];
    if (!resolve_parent(path, parent, leaf, true)) return core::RpcStatus::Fs;

    DirLoc existing{};
    bool existed = find_entry_in_dir(parent, leaf, existing);
    if (existed) {
        if ((existing.attr & kAttrDirectory) != 0u) return core::RpcStatus::Fs;
        if (existing.first_cluster >= 2u) free_chain(existing.first_cluster);
    }

    uint32_t first_clus = 0u;
    uint32_t prev_clus = 0u;
    size_t written = 0u;
    while (written < len) {
        uint32_t clus = alloc_cluster(prev_clus);
        if (clus == 0u) {
            if (first_clus >= 2u) free_chain(first_clus);
            return core::RpcStatus::Fs;
        }
        if (first_clus == 0u) first_clus = clus;
        prev_clus = clus;

        uint32_t base_lba = cluster_to_lba(clus);
        for (uint32_t s = 0; s < sec_per_clus_; ++s) {
            if (written < len) {
                size_t take = len - written;
                if (take >= 512u) {
                    std::memcpy(sec_, data + written, 512u);
                    written += 512u;
                } else {
                    std::memset(sec_, 0, 512u);
                    std::memcpy(sec_, data + written, take);
                    written += take;
                }
            } else {
                std::memset(sec_, 0, 512u);
            }
            if (!write_sector(base_lba + s)) {
                free_chain(first_clus);
                return core::RpcStatus::Fs;
            }
        }
    }

    uint32_t slot_lba = existing.lba;
    uint16_t slot_off = existing.offset;
    if (!existed) {
        if (!find_free_slot_in_dir(parent, slot_lba, slot_off)) {
            if (first_clus >= 2u) free_chain(first_clus);
            return core::RpcStatus::Fs;
        }
    }
    if (!read_sector(slot_lba)) {
        if (first_clus >= 2u) free_chain(first_clus);
        return core::RpcStatus::Fs;
    }
    uint8_t* e = sec_ + slot_off;
    std::memset(e, 0, 32);
    std::memcpy(e, leaf, 11);
    e[11] = kAttrArchive;
    write_cluster_hi_lo(e, first_clus);
    utils::wr32_le(e + 28, static_cast<uint32_t>(len));
    if (!write_sector(slot_lba)) {
        if (first_clus >= 2u) free_chain(first_clus);
        return core::RpcStatus::Fs;
    }
    if (sync_fn_) sync_fn_(ctx_);
    return core::RpcStatus::Ok;
}

core::RpcStatus Fat32Fs::delete_file(const char* path) {
    if (!mounted_) return core::RpcStatus::NoCard;
    if (!write_fn_) return core::RpcStatus::Unsupported;
    DirLoc loc{};
    if (!resolve_path(path, loc) || (loc.attr & kAttrDirectory) != 0u) {
        return core::RpcStatus::Fs;
    }
    if (loc.first_cluster >= 2u) free_chain(loc.first_cluster);
    if (!read_sector(loc.lba)) return core::RpcStatus::Fs;
    sec_[loc.offset] = 0xE5u;
    if (!write_sector(loc.lba)) return core::RpcStatus::Fs;
    if (sync_fn_) sync_fn_(ctx_);
    return core::RpcStatus::Ok;
}

}  // namespace bk::drivers
