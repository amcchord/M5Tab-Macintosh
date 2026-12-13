// Shared native BlockMove / BlockMoveData and swap-free MOVE16 helpers.
#pragma once

#include <cstdint>
#include <cstring>

// Verified unmodified Mac OS 8.1 _BlockMove ($A02E / $A22E) prologue at [0x04B8]:
//   74F4        MOVEQ #-12, D2
//   D480        ADD.L D0, D2
//   6FCA        BLE.S small_copy
//   0801 0009   BTST  #9, D1       ; 0 = BlockMove (flush), 1 = BlockMoveData (no flush)
//   660C        BNE.S skip_flush
//   2F00        MOVE.L D0, -(SP)
//   2F09        MOVE.L A1, -(SP)
//   6106        BSR.S copy
//   60FF ...    BRA.L flush_cache
static constexpr uint16_t kMacOs81BlockMoveSig[10] = {
    0x74F4, 0xD480, 0x6FCA, 0x0801, 0x0009,
    0x660C, 0x2F00, 0x2F09, 0x6106, 0x60FF,
};

template <typename ReadWordFn>
static inline bool NativeBlockMoveMatchesMacOs81(ReadWordFn &&read_word,
                                                 uint32_t vector,
                                                 uint32_t ram_size) {
    if ((vector & 1u) != 0 || vector >= ram_size || ram_size - vector < sizeof(kMacOs81BlockMoveSig)) {
        return false;
    }
    for (uint32_t i = 0; i < 10; ++i) {
        if (read_word(vector + i * 2u) != kMacOs81BlockMoveSig[i]) {
            return false;
        }
    }
    return true;
}

struct NativeBlockMoveMemory {
    uint8_t *ram_base;
    uint32_t ram_size;
    uint32_t rom_base_mac;
    const uint8_t *rom_base_host;
    uint32_t rom_size;
    bool frame_direct;
    uint32_t frame_base_mac;
    uint8_t *frame_base_host;
    uint32_t frame_size;
};

template <typename MarkDirtyFn, typename FlushCacheFn, typename GetByteFn, typename PutByteFn>
static inline void NativeBlockMoveExecute(const NativeBlockMoveMemory &mem,
                                          uint32_t src, uint32_t dst,
                                          int32_t byte_count, bool flush_cache,
                                          MarkDirtyFn &&mark_dirty,
                                          FlushCacheFn &&flush_code_cache,
                                          GetByteFn &&get_byte_fn,
                                          PutByteFn &&put_byte_fn) {
    if (byte_count <= 0) {
        return;
    }
    const uint32_t size = static_cast<uint32_t>(byte_count);
    const bool ram_src = src < mem.ram_size && size <= mem.ram_size - src;
    const bool ram_dst = dst < mem.ram_size && size <= mem.ram_size - dst;
    const bool rom_src = src >= mem.rom_base_mac &&
                         src - mem.rom_base_mac < mem.rom_size &&
                         size <= mem.rom_size - (src - mem.rom_base_mac);
    const bool frame_src = mem.frame_direct && mem.frame_base_host != nullptr &&
                           src >= mem.frame_base_mac &&
                           src - mem.frame_base_mac < mem.frame_size &&
                           size <= mem.frame_size - (src - mem.frame_base_mac);
    const bool frame_dst = mem.frame_direct && mem.frame_base_host != nullptr &&
                           dst >= mem.frame_base_mac &&
                           dst - mem.frame_base_mac < mem.frame_size &&
                           size <= mem.frame_size - (dst - mem.frame_base_mac);

    if (ram_src && ram_dst) {
        std::memmove(mem.ram_base + dst, mem.ram_base + src, size);
    } else if (rom_src && ram_dst) {
        std::memmove(mem.ram_base + dst, mem.rom_base_host + (src - mem.rom_base_mac), size);
    } else if (ram_src && frame_dst) {
        const uint32_t frame_offset = dst - mem.frame_base_mac;
        std::memmove(mem.frame_base_host + frame_offset, mem.ram_base + src, size);
        mark_dirty(frame_offset, size);
    } else if (frame_src && ram_dst) {
        std::memmove(mem.ram_base + dst, mem.frame_base_host + (src - mem.frame_base_mac), size);
    } else if (frame_src && frame_dst) {
        const uint32_t frame_offset = dst - mem.frame_base_mac;
        std::memmove(mem.frame_base_host + frame_offset,
                     mem.frame_base_host + (src - mem.frame_base_mac), size);
        mark_dirty(frame_offset, size);
    } else if (dst > src && dst - src < size) {
        for (uint32_t offset = size; offset != 0; --offset) {
            put_byte_fn(dst + offset - 1, get_byte_fn(src + offset - 1));
        }
    } else {
        for (uint32_t offset = 0; offset < size; ++offset) {
            put_byte_fn(dst + offset, get_byte_fn(src + offset));
        }
    }

    if (flush_cache && ram_dst) {
        flush_code_cache(mem.ram_base + dst, size);
    }
}

// Swap-free 16-byte aligned MOVE16 copy for guest RAM->RAM transfers, with exact
// classic UAE get_long/put_long fallback for ROM, framebuffer, or MMIO lines.
template <typename GetLongFn, typename PutLongFn>
static inline void NativeMove16Copy(uint32_t mems, uint32_t memd,
                                    uint8_t *ram_base, uint32_t ram_size,
                                    GetLongFn &&get_long_fn,
                                    PutLongFn &&put_long_fn) {
    mems &= ~15u;
    memd &= ~15u;
    if (ram_base && ram_size >= 16u && (mems | memd) <= ram_size - 16u) {
        const uint32_t *s = reinterpret_cast<const uint32_t *>(ram_base + mems);
        uint32_t *d = reinterpret_cast<uint32_t *>(ram_base + memd);
        const uint32_t w0 = s[0];
        const uint32_t w1 = s[1];
        const uint32_t w2 = s[2];
        const uint32_t w3 = s[3];
        d[0] = w0;
        d[1] = w1;
        d[2] = w2;
        d[3] = w3;
        return;
    }
    put_long_fn(memd, get_long_fn(mems));
    put_long_fn(memd + 4u, get_long_fn(mems + 4u));
    put_long_fn(memd + 8u, get_long_fn(mems + 8u));
    put_long_fn(memd + 12u, get_long_fn(mems + 12u));
}
