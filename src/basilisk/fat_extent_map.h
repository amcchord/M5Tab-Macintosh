// Precomputed FAT32 LBA extent table for O(1)/O(log E) guest image seeks.
// Walks a file's FAT32 cluster chain once at open time using bulk FAT reads
// and resolves subsequent sector-aligned and byte-level transfers directly to
// physical card LBAs without invoking FatFs's O(N) f_lseek cluster walk.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if !defined(DISK_IMAGE_HOST_TEST) && defined(ESP_PLATFORM)
#include <esp_heap_caps.h>
#endif

struct FatLbaExtent {
    uint32_t file_cluster;   // 0-based cluster index within the file
    uint32_t start_lba;      // Physical 512-byte sector LBA on the card
    uint32_t cluster_count;  // Contiguous clusters in this run
};

struct Fat32ChainInfo {
    uint32_t fat_base_lba;
    uint32_t data_base_lba;
    uint32_t sectors_per_cluster;
    uint32_t n_fatent;       // Total clusters + 2 (valid clusters: [2, n_fatent - 1])
    uint32_t start_cluster;  // First cluster of the file (>= 2)
    uint64_t file_size;      // Exact byte size of the file
};

struct FatSectorRun {
    uint32_t lba;
    uint32_t contiguous_sectors;
};

class FatExtentMap {
    static constexpr uint32_t kSectorSize = 512;
    static constexpr uint32_t kFat32Mask = 0x0FFFFFFFu;
    static constexpr uint32_t kFat32Eoc = 0x0FFFFFF8u;

    FatLbaExtent *extents_ = nullptr;
    uint32_t count_ = 0;
    uint32_t capacity_ = 0;
    uint32_t sectors_per_cluster_ = 0;
    uint32_t total_clusters_ = 0;
    uint64_t file_size_ = 0;

    static void *allocExtents(size_t bytes) {
#if !defined(DISK_IMAGE_HOST_TEST) && defined(ESP_PLATFORM)
        void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (p) return p;
#endif
        return std::malloc(bytes);
    }

    bool appendCluster(uint32_t file_cluster, uint32_t cluster_lba) {
        if (count_ > 0) {
            FatLbaExtent &last = extents_[count_ - 1];
            const uint64_t expected_lba =
                uint64_t(last.start_lba) + uint64_t(last.cluster_count) * sectors_per_cluster_;
            if (last.file_cluster + last.cluster_count == file_cluster &&
                expected_lba == cluster_lba) {
                ++last.cluster_count;
                return true;
            }
        }
        if (count_ == capacity_) {
            const uint32_t next_cap = capacity_ ? capacity_ * 2 : 16;
            auto *grown = static_cast<FatLbaExtent *>(
                allocExtents(size_t(next_cap) * sizeof(FatLbaExtent)));
            if (!grown) return false;
            if (extents_) {
                std::memcpy(grown, extents_, size_t(count_) * sizeof(FatLbaExtent));
                std::free(extents_);
            }
            extents_ = grown;
            capacity_ = next_cap;
        }
        extents_[count_++] = {file_cluster, cluster_lba, 1};
        return true;
    }

    void shrinkToFit() {
        if (!extents_ || count_ == 0 || count_ == capacity_) return;
        auto *tight = static_cast<FatLbaExtent *>(
            allocExtents(size_t(count_) * sizeof(FatLbaExtent)));
        if (!tight) return;
        std::memcpy(tight, extents_, size_t(count_) * sizeof(FatLbaExtent));
        std::free(extents_);
        extents_ = tight;
        capacity_ = count_;
    }

    static uint32_t readLe32(const uint8_t *p) {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
               (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }

public:
    FatExtentMap() = default;
    ~FatExtentMap() { clear(); }

    FatExtentMap(const FatExtentMap &) = delete;
    FatExtentMap &operator=(const FatExtentMap &) = delete;

    void clear() {
        std::free(extents_);
        extents_ = nullptr;
        count_ = 0;
        capacity_ = 0;
        sectors_per_cluster_ = 0;
        total_clusters_ = 0;
        file_size_ = 0;
    }

    bool valid() const { return extents_ != nullptr && count_ > 0 && file_size_ > 0; }
    uint32_t extentCount() const { return count_; }
    uint32_t totalClusters() const { return total_clusters_; }
    uint32_t sectorsPerCluster() const { return sectors_per_cluster_; }
    uint64_t fileSize() const { return file_size_; }

    // Walk a FAT32 cluster chain once using bulk reads into scratch.
    // Returns false (leaving map cleared) on corruption, cycle, truncation, or I/O error.
    template <typename ReadSectorsFn>
    bool buildFromFat32(const Fat32ChainInfo &info, uint8_t *scratch, size_t scratch_bytes,
                        ReadSectorsFn &&read_sectors) {
        clear();
        if (!scratch || scratch_bytes < kSectorSize) return false;
        if (info.sectors_per_cluster == 0 || info.file_size == 0) return false;
        if (info.n_fatent <= 2 || info.start_cluster < 2 || info.start_cluster >= info.n_fatent) {
            return false;
        }

        const uint64_t cluster_bytes = uint64_t(info.sectors_per_cluster) * kSectorSize;
        const uint64_t expected_clusters_64 = (info.file_size + cluster_bytes - 1) / cluster_bytes;
        if (expected_clusters_64 == 0 || expected_clusters_64 > info.n_fatent - 2) return false;
        const uint32_t expected_clusters = static_cast<uint32_t>(expected_clusters_64);
        // Cap chain walk to catch cycles while tolerating modest preallocation tails.
        const uint32_t max_clusters =
            std::min<uint32_t>(info.n_fatent - 2,
                               expected_clusters <= UINT32_MAX - 64 ? expected_clusters + 64 : UINT32_MAX);

        const uint32_t total_fat_sectors =
            static_cast<uint32_t>((uint64_t(info.n_fatent) * 4 + kSectorSize - 1) / kSectorSize);
        const uint32_t window_cap_sectors = static_cast<uint32_t>(scratch_bytes / kSectorSize);

        sectors_per_cluster_ = info.sectors_per_cluster;
        file_size_ = info.file_size;

        uint32_t cached_fat_sector = 0;
        uint32_t cached_fat_count = 0;
        uint32_t cluster = info.start_cluster;
        uint32_t file_cluster = 0;

        while (true) {
            if (cluster < 2 || cluster >= info.n_fatent || file_cluster >= max_clusters) {
                clear();
                return false;
            }
            const uint32_t cluster_lba =
                info.data_base_lba + (cluster - 2) * info.sectors_per_cluster;
            if (!appendCluster(file_cluster, cluster_lba)) {
                clear();
                return false;
            }
            ++file_cluster;

            const uint64_t fat_byte_off = uint64_t(cluster) * 4;
            const uint32_t fat_rel_sector = static_cast<uint32_t>(fat_byte_off / kSectorSize);
            const uint32_t fat_sector_off = static_cast<uint32_t>(fat_byte_off % kSectorSize);
            if (fat_rel_sector >= total_fat_sectors) {
                clear();
                return false;
            }

            if (cached_fat_count == 0 || fat_rel_sector < cached_fat_sector ||
                fat_rel_sector >= cached_fat_sector + cached_fat_count) {
                const uint32_t remaining = total_fat_sectors - fat_rel_sector;
                const uint32_t to_read = std::min(window_cap_sectors, remaining);
                if (!read_sectors(info.fat_base_lba + fat_rel_sector, to_read, scratch)) {
                    clear();
                    return false;
                }
                cached_fat_sector = fat_rel_sector;
                cached_fat_count = to_read;
            }

            const uint8_t *entry_ptr =
                scratch + size_t(fat_rel_sector - cached_fat_sector) * kSectorSize + fat_sector_off;
            const uint32_t next = readLe32(entry_ptr) & kFat32Mask;
            if (next >= kFat32Eoc) {
                break;
            }
            cluster = next;
        }

        if (file_cluster < expected_clusters) {
            clear();
            return false;
        }

        total_clusters_ = file_cluster;
        shrinkToFit();
        return true;
    }

    // Resolve a 0-based 512-byte sector index inside the file to a physical LBA
    // and the number of contiguous sectors remaining in that extent.
    FatSectorRun resolveSector(uint32_t file_sector) const {
        if (!valid()) return {0, 0};
        const uint32_t cluster = file_sector / sectors_per_cluster_;
        const uint32_t sec_in_cluster = file_sector % sectors_per_cluster_;
        if (cluster >= total_clusters_) return {0, 0};

        uint32_t idx = 0;
        if (count_ > 1) {
            uint32_t lo = 0, hi = count_;
            while (lo + 1 < hi) {
                const uint32_t mid = lo + (hi - lo) / 2;
                if (extents_[mid].file_cluster <= cluster) {
                    lo = mid;
                } else {
                    hi = mid;
                }
            }
            idx = lo;
        }

        const FatLbaExtent &ext = extents_[idx];
        const uint32_t delta_clusters = cluster - ext.file_cluster;
        const uint32_t lba =
            ext.start_lba + delta_clusters * sectors_per_cluster_ + sec_in_cluster;
        const uint32_t remaining_clusters = ext.cluster_count - delta_clusters;
        const uint32_t contiguous = remaining_clusters * sectors_per_cluster_ - sec_in_cluster;
        return {lba, contiguous};
    }

    // Byte-level read or in-place write over the extent-mapped image.
    // Clamps to fileSize(); never extends the file.
    template <typename DmaCompatFn, typename ReadSectorsFn, typename WriteSectorsFn>
    size_t transfer(bool writing, uint64_t offset, uint8_t *data, size_t length,
                    uint8_t *scratch, size_t scratch_bytes,
                    DmaCompatFn &&dma_compatible,
                    ReadSectorsFn &&read_sectors,
                    WriteSectorsFn &&write_sectors) const {
        if (!valid() || !data || !scratch || scratch_bytes < kSectorSize) return 0;
        if (offset >= file_size_ || length == 0) return 0;

        const uint64_t avail = file_size_ - offset;
        const size_t total = static_cast<size_t>(std::min<uint64_t>(length, avail));
        const uint32_t max_scratch_sectors = static_cast<uint32_t>(scratch_bytes / kSectorSize);

        size_t done = 0;
        while (done < total) {
            const uint64_t cur = offset + done;
            const uint32_t file_sector = static_cast<uint32_t>(cur / kSectorSize);
            const uint32_t sec_off = static_cast<uint32_t>(cur % kSectorSize);
            const size_t remaining = total - done;

            const FatSectorRun run = resolveSector(file_sector);
            if (run.contiguous_sectors == 0) break;

            // Unaligned start or tail smaller than a full sector: bounce 1 sector via scratch.
            if (sec_off != 0 || remaining < kSectorSize) {
                const size_t chunk = std::min<size_t>(kSectorSize - sec_off, remaining);
                if (!read_sectors(run.lba, 1, scratch)) break;
                if (writing) {
                    std::memcpy(scratch + sec_off, data + done, chunk);
                    if (!write_sectors(run.lba, 1, scratch)) break;
                } else {
                    std::memcpy(data + done, scratch + sec_off, chunk);
                }
                done += chunk;
                continue;
            }

            // Sector-aligned full-sector burst within this contiguous extent.
            const uint32_t full_sectors = static_cast<uint32_t>(remaining / kSectorSize);
            const uint32_t extent_sectors = std::min(full_sectors, run.contiguous_sectors);
            const size_t direct_bytes = size_t(extent_sectors) * kSectorSize;

            if (dma_compatible(data + done, direct_bytes)) {
                const bool ok = writing
                    ? write_sectors(run.lba, extent_sectors, data + done)
                    : read_sectors(run.lba, extent_sectors, data + done);
                if (!ok) break;
                done += direct_bytes;
                continue;
            }

            const uint32_t burst_sectors = std::min(extent_sectors, max_scratch_sectors);
            const size_t burst_bytes = size_t(burst_sectors) * kSectorSize;
            if (writing) {
                std::memcpy(scratch, data + done, burst_bytes);
                if (!write_sectors(run.lba, burst_sectors, scratch)) break;
            } else {
                if (!read_sectors(run.lba, burst_sectors, scratch)) break;
                std::memcpy(data + done, scratch, burst_bytes);
            }
            done += burst_bytes;
        }

        return done;
    }
};
