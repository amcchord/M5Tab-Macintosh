// PSRAM-resident 4-way set-associative 16 KB block and read-ahead cache
// for guest disk and CD-ROM images.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if !defined(DISK_IMAGE_HOST_TEST) && defined(ESP_PLATFORM)
#include <esp_heap_caps.h>
#endif

struct BlockCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t bypasses = 0;
    uint64_t writes_updated = 0;
    uint64_t writes_invalidated = 0;
    uint64_t bytes_from_cache = 0;
    uint64_t bytes_from_backing = 0;
};

class BlockCache {
    static constexpr uint32_t kLineShift = 14;
    static constexpr uint32_t kLineSize = 1u << kLineShift;  // 16 KB (32 sectors)
    static constexpr uint32_t kWays = 4;
    static constexpr size_t kAlignment = 128;                // ESP32-P4 PSRAM DMA alignment
    static constexpr size_t kMaxCachedRead = 32 * 1024;      // Bypass >32 KB streaming reads

    struct Entry {
        uint32_t handle_id;    // 0 = empty/invalid
        uint32_t block_index;  // offset >> kLineShift
        uint32_t valid_bytes;  // <= kLineSize (handles EOF partial blocks)
        uint32_t last_use;     // Monotonic LRU clock
    };

    uint8_t *data_ = nullptr;
    Entry *entries_ = nullptr;
    uint32_t num_sets_ = 0;
    uint32_t lru_clock_ = 0;
    BlockCacheStats stats_{};

    uint32_t setIndex(uint32_t handle_id, uint32_t block_index) const {
        return (block_index ^ (handle_id * 2654435761u)) & (num_sets_ - 1u);
    }

    uint8_t *linePtr(uint32_t slot) const {
        return data_ + size_t(slot) * kLineSize;
    }

    int findWay(uint32_t set, uint32_t handle_id, uint32_t block_index) const {
        const uint32_t base = set * kWays;
        for (uint32_t w = 0; w < kWays; ++w) {
            const Entry &e = entries_[base + w];
            if (e.handle_id == handle_id && e.block_index == block_index) {
                return static_cast<int>(base + w);
            }
        }
        return -1;
    }

    uint32_t pickVictim(uint32_t set) const {
        const uint32_t base = set * kWays;
        uint32_t victim = base;
        uint32_t oldest_age = 0;
        for (uint32_t w = 0; w < kWays; ++w) {
            const Entry &e = entries_[base + w];
            if (e.handle_id == 0) return base + w;
            const uint32_t age = lru_clock_ - e.last_use;
            if (w == 0 || age > oldest_age) {
                oldest_age = age;
                victim = base + w;
            }
        }
        return victim;
    }

    static uint8_t *allocAlignedData(size_t bytes) {
#if !defined(DISK_IMAGE_HOST_TEST) && defined(ESP_PLATFORM)
        return static_cast<uint8_t *>(
            heap_caps_aligned_alloc(kAlignment, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
#else
        return static_cast<uint8_t *>(std::aligned_alloc(kAlignment, bytes));
#endif
    }

    static Entry *allocEntries(size_t count) {
        const size_t bytes = count * sizeof(Entry);
#if !defined(DISK_IMAGE_HOST_TEST) && defined(ESP_PLATFORM)
        void *p = heap_caps_calloc(count, sizeof(Entry), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (p) return static_cast<Entry *>(p);
#endif
        return static_cast<Entry *>(std::calloc(count, sizeof(Entry)));
    }

public:
    BlockCache() = default;
    ~BlockCache() { reset(); }

    BlockCache(const BlockCache &) = delete;
    BlockCache &operator=(const BlockCache &) = delete;

    void reset() {
        std::free(data_);
        std::free(entries_);
        data_ = nullptr;
        entries_ = nullptr;
        num_sets_ = 0;
        lru_clock_ = 0;
        stats_ = {};
    }

    bool enabled() const { return data_ != nullptr && entries_ != nullptr && num_sets_ > 0; }
    uint32_t lineSize() const { return kLineSize; }
    uint32_t numSets() const { return num_sets_; }
    uint32_t ways() const { return kWays; }
    size_t capacityBytes() const { return size_t(num_sets_) * kWays * kLineSize; }
    const BlockCacheStats &stats() const { return stats_; }

    // Allocate the largest power-of-2 set count (up to 64 sets = 4 MB) fitting within budget.
    bool initForBudget(size_t budget_bytes) {
        reset();
        const size_t min_bytes = size_t(kWays) * kLineSize;  // 64 KB (1 set x 4 ways)
        if (budget_bytes < min_bytes) return false;

        uint32_t sets = 1;
        while (sets < 64 && size_t(sets * 2) * min_bytes <= budget_bytes) {
            sets *= 2;
        }
        while (sets >= 1) {
            const size_t total_lines = size_t(sets) * kWays;
            const size_t total_bytes = total_lines * kLineSize;
            uint8_t *mem = allocAlignedData(total_bytes);
            if (mem) {
                Entry *ent = allocEntries(total_lines);
                if (ent) {
                    data_ = mem;
                    entries_ = ent;
                    num_sets_ = sets;
                    return true;
                }
                std::free(mem);
            }
            sets /= 2;
        }
        return false;
    }

#if !defined(DISK_IMAGE_HOST_TEST) && defined(ESP_PLATFORM)
    bool initFromFreePsram(size_t reserve_bytes = 3 * 1024 * 1024,
                           size_t max_bytes = 4 * 1024 * 1024) {
        const size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
        if (free_psram <= reserve_bytes) return false;
        const size_t avail = std::min(free_psram - reserve_bytes, largest);
        const size_t budget = std::min(avail, max_bytes);
        return initForBudget(budget);
    }
#endif

    void invalidateHandle(uint32_t handle_id) {
        if (!enabled() || handle_id == 0) return;
        const uint32_t total = num_sets_ * kWays;
        for (uint32_t i = 0; i < total; ++i) {
            if (entries_[i].handle_id == handle_id) {
                entries_[i].handle_id = 0;
                entries_[i].valid_bytes = 0;
            }
        }
    }

    template <typename ReadBackingFn>
    size_t read(uint32_t handle_id, uint64_t offset, uint8_t *dst, size_t length,
                ReadBackingFn &&read_backing) {
        if (!dst || length == 0) return 0;
        if (!enabled() || handle_id == 0) {
            const size_t got = read_backing(offset, dst, length);
            stats_.bytes_from_backing += got;
            return got;
        }
        if (length > kMaxCachedRead) {
            ++stats_.bypasses;
            const size_t got = read_backing(offset, dst, length);
            stats_.bytes_from_backing += got;
            return got;
        }

        size_t done = 0;
        while (done < length) {
            const uint64_t cur = offset + done;
            const uint32_t block_idx = static_cast<uint32_t>(cur >> kLineShift);
            const uint32_t block_off = static_cast<uint32_t>(cur & (kLineSize - 1u));
            const size_t remaining = length - done;
            const uint32_t set = setIndex(handle_id, block_idx);

            int slot = findWay(set, handle_id, block_idx);
            if (slot >= 0) {
                Entry &e = entries_[slot];
                e.last_use = ++lru_clock_;
                ++stats_.hits;
                if (block_off >= e.valid_bytes) break;
                const size_t avail = e.valid_bytes - block_off;
                const size_t chunk = std::min(remaining, avail);
                std::memcpy(dst + done, linePtr(static_cast<uint32_t>(slot)) + block_off, chunk);
                done += chunk;
                stats_.bytes_from_cache += chunk;
                if (e.valid_bytes < kLineSize && block_off + chunk == e.valid_bytes) break;
            } else {
                const uint32_t victim = pickVictim(set);
                Entry &e = entries_[victim];
                e.handle_id = 0;
                e.valid_bytes = 0;
                ++stats_.misses;

                uint8_t *line = linePtr(victim);
                const uint64_t block_base = uint64_t(block_idx) << kLineShift;
                const size_t filled = read_backing(block_base, line, kLineSize);
                stats_.bytes_from_backing += filled;
                if (filled == 0) break;

                e.handle_id = handle_id;
                e.block_index = block_idx;
                e.valid_bytes = static_cast<uint32_t>(filled);
                e.last_use = ++lru_clock_;

                if (block_off >= filled) break;
                const size_t avail = filled - block_off;
                const size_t chunk = std::min(remaining, avail);
                std::memcpy(dst + done, line + block_off, chunk);
                done += chunk;
                if (filled < kLineSize && block_off + chunk == filled) break;
            }
        }
        return done;
    }

    void onWrite(uint32_t handle_id, uint64_t offset, const uint8_t *src, size_t length) {
        if (!enabled() || handle_id == 0 || !src || length == 0) return;

        size_t done = 0;
        while (done < length) {
            const uint64_t cur = offset + done;
            const uint32_t block_idx = static_cast<uint32_t>(cur >> kLineShift);
            const uint32_t block_off = static_cast<uint32_t>(cur & (kLineSize - 1u));
            const size_t chunk = std::min<size_t>(length - done, kLineSize - block_off);
            const uint32_t set = setIndex(handle_id, block_idx);

            const int slot = findWay(set, handle_id, block_idx);
            if (slot >= 0) {
                Entry &e = entries_[slot];
                if (block_off <= e.valid_bytes) {
                    std::memcpy(linePtr(static_cast<uint32_t>(slot)) + block_off, src + done, chunk);
                    const uint32_t end_off = block_off + static_cast<uint32_t>(chunk);
                    if (end_off > e.valid_bytes) e.valid_bytes = end_off;
                    ++stats_.writes_updated;
                } else {
                    e.handle_id = 0;
                    e.valid_bytes = 0;
                    ++stats_.writes_invalidated;
                }
            }
            done += chunk;
        }
    }
};
