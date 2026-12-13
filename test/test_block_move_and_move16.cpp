// Host unit tests for TAQ-329: Mac OS 8.1 native _BlockMove/_BlockMoveData
// and swap-free 68040 MOVE16 semantics.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "native_block_move.h"

namespace {

struct FakeGuestMem {
    static constexpr uint32_t kRamSize = 64 * 1024;
    static constexpr uint32_t kRomBase = 0x40800000u;
    static constexpr uint32_t kRomSize = 4096;
    static constexpr uint32_t kFrameBase = 0xF9000000u;
    static constexpr uint32_t kFrameSize = 8192;
    static constexpr uint32_t kMmioBase = 0x50000000u;
    static constexpr uint32_t kMmioSize = 256;

    alignas(128) uint8_t ram[kRamSize];
    alignas(128) uint8_t rom[kRomSize];
    alignas(128) uint8_t frame[kFrameSize];
    uint8_t mmio[kMmioSize];

    uint32_t dirty_calls = 0;
    uint32_t last_dirty_off = 0;
    uint32_t last_dirty_len = 0;
    uint32_t flush_calls = 0;
    const uint8_t *last_flush_ptr = nullptr;
    uint32_t last_flush_len = 0;

    FakeGuestMem() {
        std::mt19937 rng(0xB10C002Eu);
        for (auto &b : ram) b = uint8_t(rng() & 0xff);
        for (auto &b : rom) b = uint8_t(rng() & 0xff);
        for (auto &b : frame) b = uint8_t(rng() & 0xff);
        for (auto &b : mmio) b = uint8_t(rng() & 0xff);
    }

    uint8_t getByte(uint32_t addr) const {
        if (addr < kRamSize) return ram[addr];
        if (addr >= kRomBase && addr - kRomBase < kRomSize) return rom[addr - kRomBase];
        if (addr >= kFrameBase && addr - kFrameBase < kFrameSize) return frame[addr - kFrameBase];
        if (addr >= kMmioBase && addr - kMmioBase < kMmioSize) return mmio[addr - kMmioBase];
        return 0;
    }

    void putByte(uint32_t addr, uint8_t v) {
        if (addr < kRamSize) { ram[addr] = v; return; }
        if (addr >= kFrameBase && addr - kFrameBase < kFrameSize) {
            frame[addr - kFrameBase] = v;
            ++dirty_calls;
            last_dirty_off = addr - kFrameBase;
            last_dirty_len = 1;
            return;
        }
        if (addr >= kMmioBase && addr - kMmioBase < kMmioSize) { mmio[addr - kMmioBase] = v; }
    }

    uint32_t getLongBE(uint32_t addr) const {
        return (uint32_t(getByte(addr)) << 24) |
               (uint32_t(getByte(addr + 1)) << 16) |
               (uint32_t(getByte(addr + 2)) << 8) |
               uint32_t(getByte(addr + 3));
    }

    void putLongBE(uint32_t addr, uint32_t v) {
        putByte(addr + 0, uint8_t(v >> 24));
        putByte(addr + 1, uint8_t(v >> 16));
        putByte(addr + 2, uint8_t(v >> 8));
        putByte(addr + 3, uint8_t(v));
    }

    void writeWordBE(uint32_t addr, uint16_t v) {
        putByte(addr + 0, uint8_t(v >> 8));
        putByte(addr + 1, uint8_t(v));
    }

    uint16_t readWordBE(uint32_t addr) const {
        return uint16_t((uint16_t(getByte(addr)) << 8) | getByte(addr + 1));
    }

    NativeBlockMoveMemory desc() {
        return {
            ram, kRamSize,
            kRomBase, rom, kRomSize,
            true, kFrameBase, frame, kFrameSize
        };
    }
};

static void testSignatureMatching() {
    FakeGuestMem mem;
    const uint32_t vec = 0x1200;
    for (size_t i = 0; i < 10; ++i) {
        mem.writeWordBE(vec + uint32_t(i * 2), kMacOs81BlockMoveSig[i]);
    }
    auto reader = [&](uint32_t a) { return mem.readWordBE(a); };
    assert(NativeBlockMoveMatchesMacOs81(reader, vec, FakeGuestMem::kRamSize));

    // Odd or out-of-range vector must be rejected.
    assert(!NativeBlockMoveMatchesMacOs81(reader, vec + 1, FakeGuestMem::kRamSize));
    assert(!NativeBlockMoveMatchesMacOs81(reader, FakeGuestMem::kRamSize - 10, FakeGuestMem::kRamSize));

    // Third-party hook mutating any word must be rejected.
    mem.writeWordBE(vec + 8, 0x4E75);
    assert(!NativeBlockMoveMatchesMacOs81(reader, vec, FakeGuestMem::kRamSize));
}

static void testBlockMoveVsBlockMoveDataSemantics() {
    FakeGuestMem mem;
    auto runMove = [&](uint16_t opcode, uint32_t src, uint32_t dst, int32_t count) {
        const bool flush = (opcode & 0x0200u) == 0;
        NativeBlockMoveExecute(
            mem.desc(), src, dst, count, flush,
            [&](uint32_t off, uint32_t len) {
                ++mem.dirty_calls;
                mem.last_dirty_off = off;
                mem.last_dirty_len = len;
            },
            [&](void *ptr, uint32_t len) {
                ++mem.flush_calls;
                mem.last_flush_ptr = static_cast<const uint8_t *>(ptr);
                mem.last_flush_len = len;
            },
            [&](uint32_t a) { return mem.getByte(a); },
            [&](uint32_t a, uint8_t v) { mem.putByte(a, v); });
    };

    // 1. _BlockMove ($A02E) overlapping forward RAM->RAM flushes code cache.
    std::vector<uint8_t> snap(mem.ram + 0x100, mem.ram + 0x100 + 300);
    runMove(0xA02Eu, 0x100, 0x140, 300);
    assert(std::memcmp(mem.ram + 0x140, snap.data(), 300) == 0);
    assert(mem.flush_calls == 1 && mem.last_flush_ptr == mem.ram + 0x140 && mem.last_flush_len == 300);

    // 2. _BlockMoveData ($A22E) and ($A32E) overlapping backward RAM->RAM skip FlushCodeCache!
    snap.assign(mem.ram + 0x140, mem.ram + 0x140 + 300);
    runMove(0xA22Eu, 0x140, 0x110, 300);
    assert(std::memcmp(mem.ram + 0x110, snap.data(), 300) == 0);
    assert(mem.flush_calls == 1);  // Unchanged!

    snap.assign(mem.ram + 0x200, mem.ram + 0x200 + 128);
    runMove(0xA32Eu, 0x200, 0x300, 128);
    assert(std::memcmp(mem.ram + 0x300, snap.data(), 128) == 0);
    assert(mem.flush_calls == 1);  // Still unchanged!

    // 3. _BlockMove ($A12E) ROM->RAM flushes code cache.
    runMove(0xA12Eu, FakeGuestMem::kRomBase + 32, 0x500, 256);
    assert(std::memcmp(mem.ram + 0x500, mem.rom + 32, 256) == 0);
    assert(mem.flush_calls == 2 && mem.last_flush_ptr == mem.ram + 0x500 && mem.last_flush_len == 256);

    // 4. RAM->Direct Framebuffer marks dirty range and skips code-cache flush.
    runMove(0xA02Eu, 0x600, FakeGuestMem::kFrameBase + 64, 512);
    assert(std::memcmp(mem.frame + 64, mem.ram + 0x600, 512) == 0);
    assert(mem.dirty_calls == 1 && mem.last_dirty_off == 64 && mem.last_dirty_len == 512);
    assert(mem.flush_calls == 2);

    // 5. MMIO overlap fallback (byte-by-byte).
    std::vector<uint8_t> mmio_snap(mem.mmio + 10, mem.mmio + 40);
    runMove(0xA22Eu, FakeGuestMem::kMmioBase + 10, FakeGuestMem::kMmioBase + 20, 30);
    assert(std::memcmp(mem.mmio + 20, mmio_snap.data(), 30) == 0);

    // 6. Zero and negative byte_count are no-ops.
    runMove(0xA02Eu, 0x100, 0x200, 0);
    runMove(0xA02Eu, 0x100, 0x200, -42);
    assert(mem.flush_calls == 2);
}

static void testMove16DifferentialEquivalence() {
    FakeGuestMem fast_mem, ref_mem;
    std::memcpy(ref_mem.ram, fast_mem.ram, sizeof(fast_mem.ram));
    std::memcpy(ref_mem.rom, fast_mem.rom, sizeof(fast_mem.rom));
    std::memcpy(ref_mem.frame, fast_mem.frame, sizeof(fast_mem.frame));

    auto runFastMove16 = [&](uint32_t src, uint32_t dst) {
        NativeMove16Copy(
            src, dst, fast_mem.ram, FakeGuestMem::kRamSize,
            [&](uint32_t a) { return fast_mem.getLongBE(a); },
            [&](uint32_t a, uint32_t v) { fast_mem.putLongBE(a, v); });
    };
    auto runRefMove16 = [&](uint32_t src, uint32_t dst) {
        src &= ~15u;
        dst &= ~15u;
        ref_mem.putLongBE(dst + 0, ref_mem.getLongBE(src + 0));
        ref_mem.putLongBE(dst + 4, ref_mem.getLongBE(src + 4));
        ref_mem.putLongBE(dst + 8, ref_mem.getLongBE(src + 8));
        ref_mem.putLongBE(dst + 12, ref_mem.getLongBE(src + 12));
    };

    // Test misaligned inputs, self-copy (srcreg == dstreg), RAM->RAM, ROM->RAM, RAM->FB.
    const std::pair<uint32_t, uint32_t> cases[] = {
        {0x0003u, 0x0107u},                                         // RAM->RAM misaligned
        {0x020Fu, 0x0202u},                                         // Same 16B line (srcreg==dstreg)
        {FakeGuestMem::kRamSize - 16u, 0x0300u},                    // Exact end of RAM
        {FakeGuestMem::kRomBase + 0x25u, 0x0400u},                  // ROM->RAM slow path
        {0x0500u, FakeGuestMem::kFrameBase + 0x43u},                // RAM->FB slow path + dirty
    };
    for (auto [s, d] : cases) {
        runFastMove16(s, d);
        runRefMove16(s, d);
        assert(std::memcmp(fast_mem.ram, ref_mem.ram, sizeof(fast_mem.ram)) == 0);
        assert(std::memcmp(fast_mem.frame, ref_mem.frame, sizeof(fast_mem.frame)) == 0);
    }
    assert(fast_mem.dirty_calls > 0);
}

}  // namespace

int main() {
    testSignatureMatching();
    testBlockMoveVsBlockMoveDataSemantics();
    testMove16DifferentialEquivalence();
    std::printf("PASS: Mac OS 8.1 _BlockMove/_BlockMoveData and swap-free MOVE16 tests\n");
    return 0;
}
