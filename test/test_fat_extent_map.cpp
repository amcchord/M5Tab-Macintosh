// Host unit tests for FatExtentMap and extent-mapped NativeGuestImage I/O.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "fat_extent_map.h"

namespace {

constexpr uint32_t kSectorSize = 512;

struct FakeSdCard {
    std::vector<uint8_t> data;
    uint32_t fat_base = 32;
    uint32_t fat_sectors = 16;
    uint32_t data_base = 48;
    uint32_t sectors_per_cluster = 4;  // 2 KB clusters for compact tests
    uint32_t n_fatent = 256;
    uint32_t fat_read_calls = 0;
    uint32_t data_read_calls = 0;
    uint32_t data_write_calls = 0;
    bool inject_read_error = false;
    bool inject_write_error = false;

    explicit FakeSdCard(uint32_t total_sectors = 2048)
        : data(total_sectors * kSectorSize, 0) {}

    void setFat32Entry(uint32_t cluster, uint32_t value) {
        const size_t off = size_t(fat_base) * kSectorSize + size_t(cluster) * 4;
        assert(off + 4 <= data.size());
        data[off + 0] = uint8_t(value & 0xff);
        data[off + 1] = uint8_t((value >> 8) & 0xff);
        data[off + 2] = uint8_t((value >> 16) & 0xff);
        data[off + 3] = uint8_t((value >> 24) & 0xff);
    }

    uint32_t clusterLba(uint32_t cluster) const {
        return data_base + (cluster - 2) * sectors_per_cluster;
    }

    void writeClusterData(uint32_t cluster, const uint8_t *src, size_t len) {
        const size_t off = size_t(clusterLba(cluster)) * kSectorSize;
        assert(off + len <= data.size());
        memcpy(&data[off], src, len);
    }

    bool readSectors(uint32_t lba, uint32_t count, uint8_t *dst) {
        if (inject_read_error) return false;
        const size_t off = size_t(lba) * kSectorSize;
        const size_t bytes = size_t(count) * kSectorSize;
        assert(off + bytes <= data.size());
        if (lba >= fat_base && lba < fat_base + fat_sectors) {
            ++fat_read_calls;
        } else {
            ++data_read_calls;
        }
        memcpy(dst, &data[off], bytes);
        return true;
    }

    bool writeSectors(uint32_t lba, uint32_t count, const uint8_t *src) {
        if (inject_write_error) return false;
        const size_t off = size_t(lba) * kSectorSize;
        const size_t bytes = size_t(count) * kSectorSize;
        assert(off + bytes <= data.size());
        ++data_write_calls;
        memcpy(&data[off], src, bytes);
        return true;
    }
};

static void testContiguousSingleExtentAndLargePacketSplit() {
    FakeSdCard card(4096);
    card.sectors_per_cluster = 8;  // 4 KB clusters
    constexpr uint32_t kClusters = 12;  // 48 KB file (> 16 KB packet)
    constexpr uint64_t kFileSize = uint64_t(kClusters) * 8 * kSectorSize - 173;

    std::vector<uint8_t> ref(kFileSize);
    for (size_t i = 0; i < ref.size(); ++i) ref[i] = uint8_t((i * 31 + 7) & 0xff);

    for (uint32_t i = 0; i < kClusters; ++i) {
        const uint32_t c = 5 + i;
        card.setFat32Entry(c, (i + 1 < kClusters) ? (c + 1) : 0x0FFFFFFFu);
        const size_t off = size_t(i) * 8 * kSectorSize;
        const size_t chunk = std::min(size_t(8 * kSectorSize), ref.size() - off);
        card.writeClusterData(c, &ref[off], chunk);
    }

    alignas(128) uint8_t scratch[16 * 1024];
    Fat32ChainInfo info = {
        card.fat_base, card.data_base, card.sectors_per_cluster,
        card.n_fatent, 5, kFileSize
    };
    FatExtentMap map;
    assert(map.buildFromFat32(
        info, scratch, sizeof(scratch),
        [&](uint32_t lba, uint32_t count, uint8_t *dst) {
            return card.readSectors(lba, count, dst);
        }));
    assert(map.valid());
    assert(map.extentCount() == 1);
    assert(map.totalClusters() == kClusters);
    assert(map.fileSize() == kFileSize);
    assert(card.fat_read_calls == 1);  // Entire FAT fits in one 16 KB burst

    // Resolve start, middle, and last sector in O(1)
    auto r0 = map.resolveSector(0);
    assert(r0.lba == card.clusterLba(5) && r0.contiguous_sectors == kClusters * 8);
    auto rmid = map.resolveSector(19);
    assert(rmid.lba == card.clusterLba(5) + 19 && rmid.contiguous_sectors == kClusters * 8 - 19);

    // Full read across > 16 KB packet boundaries with misaligned destination
    alignas(128) uint8_t raw_buf[kClusters * 8 * kSectorSize + 16];
    memset(raw_buf, 0xaa, sizeof(raw_buf));
    uint8_t *misaligned = raw_buf + 4;
    const uint32_t fat_before = card.fat_read_calls;
    const size_t got = map.transfer(
        false, 0, misaligned, ref.size() + 4096, scratch, sizeof(scratch),
        [](const uint8_t *, size_t) { return false; },
        [&](uint32_t lba, uint32_t count, uint8_t *dst) {
            return card.readSectors(lba, count, dst);
        },
        [&](uint32_t lba, uint32_t count, const uint8_t *src) {
            return card.writeSectors(lba, count, src);
        });
    assert(got == ref.size());
    assert(memcmp(misaligned, ref.data(), ref.size()) == 0);
    assert(misaligned[ref.size()] == 0xaa);
    assert(raw_buf[3] == 0xaa);
    assert(card.fat_read_calls == fat_before);  // Zero FAT reads during data I/O
}

static void testFragmentedMultiExtentRandomAndBackwardSeeks() {
    FakeSdCard card(4096);
    card.sectors_per_cluster = 4;  // 2 KB clusters

    // Deliberately non-monotonic fragmented cluster chain (5 extents, 13 clusters = 26 KB):
    // [10,11,12] -> [4,5] -> [30] -> [6,7,8,9] -> [100,101,102]
    const std::vector<uint32_t> chain = {10, 11, 12, 4, 5, 30, 6, 7, 8, 9, 100, 101, 102};
    const uint64_t file_size = uint64_t(chain.size()) * 4 * kSectorSize - 37;
    std::vector<uint8_t> ref(file_size);
    std::mt19937 rng(0x19980901u);
    for (auto &b : ref) b = uint8_t(rng() & 0xff);

    for (size_t i = 0; i < chain.size(); ++i) {
        const uint32_t next = (i + 1 < chain.size()) ? chain[i + 1] : 0x0FFFFFF8u;
        // High 4 bits of FAT32 entries are reserved and must be masked out.
        card.setFat32Entry(chain[i], next | 0xF0000000u);
        const size_t off = i * 4 * kSectorSize;
        const size_t chunk = std::min(size_t(4 * kSectorSize), ref.size() - off);
        card.writeClusterData(chain[i], &ref[off], chunk);
    }

    alignas(128) uint8_t scratch[4096];  // 4 KB scratch exercises multi-burst FAT scanning
    Fat32ChainInfo info = {
        card.fat_base, card.data_base, card.sectors_per_cluster,
        card.n_fatent, chain[0], file_size
    };
    FatExtentMap map;
    assert(map.buildFromFat32(
        info, scratch, sizeof(scratch),
        [&](uint32_t lba, uint32_t count, uint8_t *dst) {
            return card.readSectors(lba, count, dst);
        }));
    assert(map.valid());
    assert(map.extentCount() == 5);
    assert(map.totalClusters() == chain.size());

    const uint32_t fat_after_open = card.fat_read_calls;
    auto readFn = [&](uint32_t lba, uint32_t count, uint8_t *dst) {
        return card.readSectors(lba, count, dst);
    };
    auto writeFn = [&](uint32_t lba, uint32_t count, const uint8_t *src) {
        return card.writeSectors(lba, count, src);
    };
    auto dmaOk = [](const uint8_t *p, size_t n) {
        return (reinterpret_cast<uintptr_t>(p) % 128) == 0 && (n % 512) == 0;
    };

    // 300 random + backward seek reads and writes across extent boundaries,
    // including sub-sector unaligned head/tail transfers and aligned DMA paths.
    alignas(128) uint8_t buf[32768 + 16];
    for (int iter = 0; iter < 300; ++iter) {
        const bool is_write = (iter % 3) == 1;
        const uint64_t off = (iter % 5 == 0)
            ? (file_size - 1 - (rng() % 700))  // Force backward/near-EOF seeks
            : (rng() % file_size);
        const size_t max_len = std::min<size_t>(sizeof(buf) - 16, file_size - off + 256);
        const size_t req_len = (rng() % std::min<size_t>(max_len, 12000)) + 1;
        const size_t expected_len = std::min<size_t>(req_len, file_size - off);
        const size_t align_shift = (iter % 4 == 0) ? 0 : ((iter % 4) * 3);
        uint8_t *ptr = buf + align_shift;

        if (is_write) {
            for (size_t i = 0; i < expected_len; ++i) ptr[i] = uint8_t(rng() & 0xff);
            const size_t wrote = map.transfer(true, off, ptr, expected_len, scratch, sizeof(scratch),
                                              dmaOk, readFn, writeFn);
            assert(wrote == expected_len);
            memcpy(&ref[off], ptr, expected_len);
        } else {
            memset(buf, 0x5c, sizeof(buf));
            const size_t got = map.transfer(false, off, ptr, req_len, scratch, sizeof(scratch),
                                            dmaOk, readFn, writeFn);
            assert(got == expected_len);
            assert(memcmp(ptr, &ref[off], expected_len) == 0);
            if (align_shift > 0) assert(buf[align_shift - 1] == 0x5c);
            assert(ptr[expected_len] == 0x5c);
        }
    }
    assert(card.fat_read_calls == fat_after_open);  // Zero FAT reads after open!

    // Out-of-bounds offset must return 0 without touching card.
    assert(map.transfer(false, file_size, buf, 512, scratch, sizeof(scratch),
                        dmaOk, readFn, writeFn) == 0);
    assert(map.transfer(false, file_size + 4096, buf, 512, scratch, sizeof(scratch),
                        dmaOk, readFn, writeFn) == 0);
}

static void testRejectsCorruptAndCyclicChains() {
    FakeSdCard card(1024);
    card.sectors_per_cluster = 4;
    alignas(128) uint8_t scratch[4096];
    auto readFn = [&](uint32_t lba, uint32_t count, uint8_t *dst) {
        return card.readSectors(lba, count, dst);
    };

    // 1. Cycle: 2 -> 3 -> 2 for a 4-cluster file
    card.setFat32Entry(2, 3);
    card.setFat32Entry(3, 2);
    Fat32ChainInfo cyc = {card.fat_base, card.data_base, 4, card.n_fatent, 2, 4 * 4 * kSectorSize};
    FatExtentMap map;
    assert(!map.buildFromFat32(cyc, scratch, sizeof(scratch), readFn));
    assert(!map.valid());

    // 2. Premature EOC (only 1 cluster mapped for a 3-cluster file)
    card.setFat32Entry(2, 0x0FFFFFFFu);
    Fat32ChainInfo trunc = {card.fat_base, card.data_base, 4, card.n_fatent, 2, 3 * 4 * kSectorSize};
    assert(!map.buildFromFat32(trunc, scratch, sizeof(scratch), readFn));
    assert(!map.valid());

    // 3. Invalid next cluster (0 / free cluster mid-chain)
    card.setFat32Entry(2, 0);
    assert(!map.buildFromFat32(trunc, scratch, sizeof(scratch), readFn));
    assert(!map.valid());

    // 4. I/O error during FAT scan
    card.setFat32Entry(2, 3);
    card.setFat32Entry(3, 4);
    card.setFat32Entry(4, 0x0FFFFFFFu);
    card.inject_read_error = true;
    assert(!map.buildFromFat32(trunc, scratch, sizeof(scratch), readFn));
    assert(!map.valid());
}

}  // namespace

int main() {
    testContiguousSingleExtentAndLargePacketSplit();
    testFragmentedMultiExtentRandomAndBackwardSeeks();
    testRejectsCorruptAndCyclicChains();
    std::printf("PASS: FatExtentMap contiguous, fragmented, random-seek, and corruption tests\n");
    return 0;
}
