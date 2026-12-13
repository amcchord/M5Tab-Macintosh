// Host unit tests for BlockCache (PSRAM 16 KB 4-way set-associative cache).
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "block_cache.h"

namespace {

struct FakeBacking {
    std::vector<uint8_t> bytes;
    uint32_t read_calls = 0;
    uint32_t write_calls = 0;

    explicit FakeBacking(size_t n) : bytes(n) {
        for (size_t i = 0; i < n; ++i) bytes[i] = uint8_t((i * 29 + (i >> 8) * 13 + 5) & 0xff);
    }

    size_t read(uint64_t offset, uint8_t *dst, size_t len) {
        ++read_calls;
        if (offset >= bytes.size() || len == 0) return 0;
        const size_t n = std::min<size_t>(len, bytes.size() - offset);
        std::memcpy(dst, &bytes[offset], n);
        return n;
    }

    size_t write(uint64_t offset, const uint8_t *src, size_t len) {
        ++write_calls;
        if (offset + len > bytes.size()) bytes.resize(offset + len, 0);
        std::memcpy(&bytes[offset], src, len);
        return len;
    }
};

static void testColdMissAndIntraLineHits() {
    BlockCache cache;
    assert(cache.initForBudget(4 * 16 * 1024));  // 1 set x 4 ways x 16 KB = 64 KB
    assert(cache.enabled());
    assert(cache.lineSize() == 16 * 1024);
    assert(cache.capacityBytes() == 64 * 1024);

    FakeBacking disk(128 * 1024);
    uint8_t buf[2048];
    auto reader = [&](uint64_t off, uint8_t *dst, size_t n) {
        assert((reinterpret_cast<uintptr_t>(dst) % 128) == 0);
        return disk.read(off, dst, n);
    };

    // First 512 B read triggers 1 aligned 16 KB fill.
    assert(cache.read(1, 0, buf, 512, reader) == 512);
    assert(std::memcmp(buf, &disk.bytes[0], 512) == 0);
    assert(disk.read_calls == 1);
    assert(cache.stats().misses == 1 && cache.stats().hits == 0);

    // Subsequent 512 B and 2 KB sequential + random reads within [0, 16 KB) incur 0 disk reads.
    for (uint64_t off : {512u, 1024u, 2048u, 14336u, 777u, 15872u}) {
        const size_t len = (off == 777u) ? 1023u : 512u;
        assert(cache.read(1, off, buf, len, reader) == len);
        assert(std::memcmp(buf, &disk.bytes[off], len) == 0);
    }
    assert(disk.read_calls == 1);
    assert(cache.stats().hits == 6);
    assert(cache.stats().misses == 1);
}

static void testCrossLineReadsAndEofClamping() {
    BlockCache cache;
    assert(cache.initForBudget(16 * 16 * 1024));  // 4 sets x 4 ways = 256 KB
    FakeBacking disk(40000);  // Not a multiple of 16 KB (2 full lines + 7232 bytes)
    std::vector<uint8_t> buf(30000);
    auto reader = [&](uint64_t off, uint8_t *dst, size_t n) {
        return disk.read(off, dst, n);
    };

    // Cross-line read straddling 16 KB and 32 KB boundaries and past EOF.
    const size_t got = cache.read(7, 15000, buf.data(), 30000, reader);
    assert(got == 25000);
    assert(std::memcmp(buf.data(), &disk.bytes[15000], 25000) == 0);
    assert(disk.read_calls == 3);

    // Re-read the partial EOF tail: must be a pure cache hit and clamp cleanly.
    const size_t tail = cache.read(7, 39000, buf.data(), 4096, reader);
    assert(tail == 1000);
    assert(std::memcmp(buf.data(), &disk.bytes[39000], 1000) == 0);
    assert(disk.read_calls == 3);

    // Read at or past EOF returns 0.
    assert(cache.read(7, 40000, buf.data(), 512, reader) == 0);
    assert(cache.read(7, 50000, buf.data(), 512, reader) == 0);
}

static void testFourWayLruPreservesHotLineAndBypassDoesNotThrash() {
    BlockCache cache;
    // 1 set x 4 ways = 64 KB so all blocks map to set 0.
    assert(cache.initForBudget(4 * 16 * 1024));
    FakeBacking disk(256 * 1024);
    uint8_t small[512];
    std::vector<uint8_t> big(48 * 1024);
    auto reader = [&](uint64_t off, uint8_t *dst, size_t n) {
        return disk.read(off, dst, n);
    };

    // Load blocks 0, 1, 2, 3 into the 4 ways.
    for (uint32_t b = 0; b < 4; ++b) {
        assert(cache.read(1, uint64_t(b) * 16384, small, 512, reader) == 512);
    }
    assert(disk.read_calls == 4);

    // Touch block 0 again so block 1 is now the LRU victim.
    assert(cache.read(1, 0, small, 512, reader) == 512);
    assert(disk.read_calls == 4);

    // Load block 4 -> must evict block 1 (LRU), preserving hot block 0!
    assert(cache.read(1, 4 * 16384, small, 512, reader) == 512);
    assert(disk.read_calls == 5);
    assert(cache.read(1, 0, small, 512, reader) == 512);
    assert(disk.read_calls == 5);  // Block 0 stayed resident!

    // Large streaming read (> 32 KB) bypasses cache and must NOT evict block 0.
    assert(cache.read(1, 8 * 16384, big.data(), big.size(), reader) == big.size());
    assert(std::memcmp(big.data(), &disk.bytes[8 * 16384], big.size()) == 0);
    assert(cache.stats().bypasses == 1);
    const uint32_t reads_after_bypass = disk.read_calls;
    assert(cache.read(1, 0, small, 512, reader) == 512);
    assert(disk.read_calls == reads_after_bypass);
}

static void testWriteCoherenceAndHandleInvalidation() {
    BlockCache cache;
    assert(cache.initForBudget(16 * 16 * 1024));
    FakeBacking d1(64 * 1024), d2(64 * 1024);
    std::vector<uint8_t> buf(4096);
    auto r1 = [&](uint64_t off, uint8_t *dst, size_t n) { return d1.read(off, dst, n); };
    auto r2 = [&](uint64_t off, uint8_t *dst, size_t n) { return d2.read(off, dst, n); };

    // Populate blocks 0 and 1 on both handle 1 and handle 2.
    assert(cache.read(1, 0, buf.data(), 512, r1) == 512);
    assert(cache.read(1, 16384, buf.data(), 512, r1) == 512);
    assert(cache.read(2, 0, buf.data(), 512, r2) == 512);
    assert(d1.read_calls == 2 && d2.read_calls == 1);

    // Write across the 16 KB boundary on handle 1 and notify cache.
    std::vector<uint8_t> patch(2048);
    for (size_t i = 0; i < patch.size(); ++i) patch[i] = uint8_t(0xE0u ^ i);
    assert(d1.write(15360, patch.data(), patch.size()) == patch.size());
    cache.onWrite(1, 15360, patch.data(), patch.size());

    // Overlapping read must return the new bytes straight from cache (0 extra reads).
    assert(cache.read(1, 15000, buf.data(), 3000, r1) == 3000);
    assert(std::memcmp(buf.data(), &d1.bytes[15000], 3000) == 0);
    assert(d1.read_calls == 2);

    // Invalidating handle 1 must drop handle 1 lines without affecting handle 2.
    cache.invalidateHandle(1);
    assert(cache.read(2, 0, buf.data(), 512, r2) == 512);
    assert(d2.read_calls == 1);  // Handle 2 still cached!
    assert(cache.read(1, 0, buf.data(), 512, r1) == 512);
    assert(d1.read_calls == 3);  // Handle 1 re-fetched!
}

static void testDisabledGracefulBypass() {
    BlockCache cache;
    assert(!cache.initForBudget(0));
    assert(!cache.enabled());
    FakeBacking disk(32768);
    uint8_t buf[1024];
    auto reader = [&](uint64_t off, uint8_t *dst, size_t n) { return disk.read(off, dst, n); };
    assert(cache.read(1, 512, buf, 1024, reader) == 1024);
    assert(std::memcmp(buf, &disk.bytes[512], 1024) == 0);
    assert(disk.read_calls == 1);
    assert(cache.read(1, 512, buf, 1024, reader) == 1024);
    assert(disk.read_calls == 2);
}

static void testRandomizedReadWriteCoherence() {
    BlockCache cache;
    assert(cache.initForBudget(8 * 16 * 1024));  // 2 sets x 4 ways = 128 KB
    FakeBacking disk(200000);
    std::mt19937 rng(0xC0FFEE98u);
    auto reader = [&](uint64_t off, uint8_t *dst, size_t n) { return disk.read(off, dst, n); };

    std::vector<uint8_t> buf(40000);
    for (int i = 0; i < 400; ++i) {
        const uint64_t off = rng() % disk.bytes.size();
        const size_t len = (rng() % ((i % 7 == 0) ? 38000 : 12000)) + 1;
        if (i % 4 == 0) {
            const size_t wlen = std::min<size_t>(len, disk.bytes.size() - off);
            for (size_t k = 0; k < wlen; ++k) buf[k] = uint8_t(rng() & 0xff);
            assert(disk.write(off, buf.data(), wlen) == wlen);
            cache.onWrite(3, off, buf.data(), wlen);
        } else {
            const size_t expected = std::min<size_t>(len, disk.bytes.size() - off);
            const size_t got = cache.read(3, off, buf.data(), len, reader);
            assert(got == expected);
            assert(std::memcmp(buf.data(), &disk.bytes[off], expected) == 0);
        }
    }
}

}  // namespace

int main() {
    testColdMissAndIntraLineHits();
    testCrossLineReadsAndEofClamping();
    testFourWayLruPreservesHotLineAndBypassDoesNotThrash();
    testWriteCoherenceAndHandleInvalidation();
    testDisabledGracefulBypass();
    testRandomizedReadWriteCoherence();
    std::printf("PASS: BlockCache 16KB 4-way LRU, coherence, bypass, and randomized tests\n");
    return 0;
}
