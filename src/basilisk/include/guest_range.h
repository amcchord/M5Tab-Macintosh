#pragma once
#include <stdint.h>

// Validate the whole contiguous range, without wrapping address + length.
inline bool GuestRangeContains(uint32_t address, uint32_t length,
                               uint32_t base, uint32_t size) {
    if (address < base || length > size) return false;
    return address - base <= size - length;
}

// Inline 32-bit guest-to-host address translation for RAM, ROM, and direct
// framebuffer; returns nullptr in 24-bit mode or for banked/MMIO addresses.
inline uint8_t *GuestTranslateFast(uint32_t addr, bool twenty_four_bit,
                                   uint8_t *ram_base, uint32_t ram_size,
                                   uint32_t rom_base_mac, uint8_t *rom_base_host, uint32_t rom_size,
                                   bool frame_direct, uint32_t frame_base_mac,
                                   uint8_t *frame_base_host, uint32_t frame_size) {
    if (twenty_four_bit) return nullptr;
    if (addr < ram_size && ram_base != nullptr) {
        return ram_base + addr;
    }
    if (addr >= rom_base_mac && addr - rom_base_mac < rom_size && rom_base_host != nullptr) {
        return rom_base_host + (addr - rom_base_mac);
    }
    if (frame_direct && frame_base_host != nullptr &&
        addr >= frame_base_mac && addr - frame_base_mac < frame_size) {
        return frame_base_host + (addr - frame_base_mac);
    }
    return nullptr;
}
