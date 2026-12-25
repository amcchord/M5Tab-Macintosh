// Guest disk files on the Tab5 native SDMMC interface. Pass sector-aligned
// packets through the FAT VFS without adding a newlib FILE buffer in between.
#pragma once

#include <atomic>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fat_extent_map.h"

#ifndef DISK_IMAGE_HOST_TEST
#include "tab5/tab5_sd_idf.h"
#include <ff.h>
#include <diskio_sdmmc.h>
#include <esp_heap_caps.h>
#include <esp_memory_utils.h>
#include <esp_timer.h>
#include <soc/soc_caps.h>
#else
#include <cstdlib>
#define BOARD_SD_MOUNT_POINT ""
#endif

#define TAB5_NATIVE_GUEST_IMAGE 1

class NativeGuestImage {
    static constexpr size_t maxPacket = 16 * 1024;
    static constexpr size_t alignment = 128;
    inline static uint8_t *packet = nullptr;
    inline static size_t packetSize = maxPacket;
    inline static std::atomic_flag packetBusy = ATOMIC_FLAG_INIT;
    int fd = -1;
    File fallback;
    FatExtentMap extent_map;
    uint64_t mapped_pos = 0;

    static bool nativeMounted() {
#ifdef DISK_IMAGE_HOST_TEST
        return getenv("TAB5_TEST_NATIVE") != nullptr;
#else
        const auto *card = Tab5SD_Card();
        return card && !(card->host.flags & SDMMC_HOST_FLAG_SPI);
#endif
    }

    static bool dmaCompatible(const uint8_t *data, size_t length) {
#ifdef DISK_IMAGE_HOST_TEST
        return !(reinterpret_cast<uintptr_t>(data) % alignment) && !(length % alignment);
#else
        const auto *card = Tab5SD_Card();
#if !SOC_SDMMC_PSRAM_DMA_CAPABLE
        if (esp_ptr_external_ram(data)) return false;
#endif
        // Use the same host predicate as sdmmc_read/write_sectors. P4 SRAM
        // and PSRAM may have different cache-line requirements.
        return card && card->host.check_buffer_alignment(card->host.slot, data, length);
#endif
    }

    static void ensurePacketLocked() {
        while (!packet && packetSize >= 4096) {
#ifdef DISK_IMAGE_HOST_TEST
            packet = static_cast<uint8_t *>(std::aligned_alloc(alignment, packetSize));
#else
            packet = static_cast<uint8_t *>(heap_caps_aligned_alloc(alignment, packetSize,
                        MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
#endif
            if (!packet) packetSize /= 2;
        }
    }

    void tryBuildExtentMap(const char *name) {
        extent_map.clear();
        mapped_pos = 0;
#ifndef DISK_IMAGE_HOST_TEST
        sdmmc_card_t *card = Tab5SD_Card();
        if (!card || (card->host.flags & SDMMC_HOST_FLAG_SPI) || card->csd.sector_size != 512) {
            return;
        }
        const BYTE pdrv = ff_diskio_get_pdrv_card(card);
        if (pdrv == 0xFF) return;
        const size_t fat_len = strlen(name) + 8;
        char *fat_path = static_cast<char *>(malloc(fat_len));
        if (!fat_path) return;
        snprintf(fat_path, fat_len, "%u:%s", static_cast<unsigned>(pdrv), name);
        FIL *fil = static_cast<FIL *>(calloc(1, sizeof(FIL)));
        Fat32ChainInfo info{};
        bool has_fat32 = false;
        if (fil) {
            if (f_open(fil, fat_path, FA_READ) == FR_OK) {
                if (fil->obj.fs && fil->obj.fs->fs_type == FS_FAT32 &&
                    fil->obj.sclust >= 2 && fil->obj.objsize > 0 && fil->obj.fs->csize > 0) {
                    info.fat_base_lba = fil->obj.fs->fatbase;
                    info.data_base_lba = fil->obj.fs->database;
                    info.sectors_per_cluster = fil->obj.fs->csize;
                    info.n_fatent = fil->obj.fs->n_fatent;
                    info.start_cluster = fil->obj.sclust;
                    info.file_size = fil->obj.objsize;
                    has_fat32 = true;
                }
                f_close(fil);
            }
            free(fil);
        }
        free(fat_path);
        if (!has_fat32) return;

        if (packetBusy.test_and_set(std::memory_order_acquire)) return;
        ensurePacketLocked();
        const int64_t t0 = esp_timer_get_time();
        const bool ok = packet && extent_map.buildFromFat32(
            info, packet, packetSize,
            [card](uint32_t lba, uint32_t count, uint8_t *dst) {
                return sdmmc_read_sectors(card, dst, lba, count) == ESP_OK;
            });
        const uint32_t elapsed_ms = static_cast<uint32_t>((esp_timer_get_time() - t0) / 1000);
        packetBusy.clear(std::memory_order_release);
        if (ok) {
            Serial.printf("[SYS] ExtentMap %s: %lu extents, %lu clusters (csize=%lu, %llu KB) in %lu ms\n",
                          name, static_cast<unsigned long>(extent_map.extentCount()),
                          static_cast<unsigned long>(extent_map.totalClusters()),
                          static_cast<unsigned long>(extent_map.sectorsPerCluster()),
                          static_cast<unsigned long long>(extent_map.fileSize() / 1024),
                          static_cast<unsigned long>(elapsed_ms));
        } else {
            Serial.printf("[SYS] ExtentMap %s: fallback to VFS\n", name);
        }
#else
        (void)name;
#endif
    }

    size_t transferExtentMapped(bool writing, uint8_t *data, size_t length) {
        if (!length) return 0;
        if (writing && (mapped_pos + length > extent_map.fileSize())) {
            // Extending past preallocated size: permanently fall back to VFS.
            extent_map.clear();
            if (lseek(fd, static_cast<off_t>(mapped_pos), SEEK_SET) < 0) return 0;
            const size_t done = transfer(true, data, length);
            mapped_pos += done;
            return done;
        }
#ifndef DISK_IMAGE_HOST_TEST
        sdmmc_card_t *card = Tab5SD_Card();
        if (!card || packetBusy.test_and_set(std::memory_order_acquire)) {
            if (lseek(fd, static_cast<off_t>(mapped_pos), SEEK_SET) < 0) return 0;
            const size_t done = transfer(writing, data, length);
            mapped_pos += done;
            return done;
        }
        ensurePacketLocked();
        size_t done = 0;
        if (packet) {
            done = extent_map.transfer(
                writing, mapped_pos, data, length, packet, packetSize,
                [](const uint8_t *p, size_t n) { return dmaCompatible(p, n); },
                [card](uint32_t lba, uint32_t count, uint8_t *dst) {
                    return sdmmc_read_sectors(card, dst, lba, count) == ESP_OK;
                },
                [card](uint32_t lba, uint32_t count, const uint8_t *src) {
                    return sdmmc_write_sectors(card, src, lba, count) == ESP_OK;
                });
        }
        packetBusy.clear(std::memory_order_release);
        mapped_pos += done;
        return done;
#else
        (void)writing;
        (void)data;
        return 0;
#endif
    }

    size_t transfer(bool writing, uint8_t *data, size_t length) {
        if (!length) return 0;
        auto direct = [&](uint8_t *buffer, size_t n) -> size_t {
            ssize_t actual = writing ? ::write(fd, buffer, n) : ::read(fd, buffer, n);
            return actual < 0 ? 0 : static_cast<size_t>(actual);
        };
        // Aligned buffers can go directly through IDF. Small byte probes use
        // FatFs's sector cache. Contending readers retain the ordinary path.
        if (length < 512 || dmaCompatible(data, length) ||
            packetBusy.test_and_set(std::memory_order_acquire))
            return direct(data, length);
        ensurePacketLocked();

        size_t done = 0;
        if (!packet) {
            done = direct(data, length);
        } else {
            // A misaligned PSRAM address would otherwise make IDF allocate a
            // bounce buffer and issue a separate SD command for every sector.
            while (done < length) {
                const size_t n = length - done < packetSize ? length - done : packetSize;
                if (writing) memcpy(packet, data + done, n);
                const size_t actual = direct(packet, n);
                if (!writing) memcpy(data + done, packet, actual);
                done += actual;
                if (actual != n) break;
            }
        }
        packetBusy.clear(std::memory_order_release);
        return done;
    }

public:
    void open(const char *name, bool readonly) {
        if (!nativeMounted()) {
            fallback = SD_FS.open(name, readonly ? FILE_READ : "r+b");
            return;
        }
        const size_t len = strlen(name) + sizeof(BOARD_SD_MOUNT_POINT);
        char *path = static_cast<char *>(malloc(len));
        if (!path) return;
        snprintf(path, len, "%s%s", BOARD_SD_MOUNT_POINT, name);
        fd = ::open(path, readonly ? O_RDONLY : O_RDWR);
        free(path);
        if (fd >= 0) {
            tryBuildExtentMap(name);
        }
    }

    explicit operator bool() const { return fd >= 0 || bool(fallback); }
    size_t size() {
        if (fd < 0) return fallback.size();
        if (extent_map.valid()) return static_cast<size_t>(extent_map.fileSize());
        struct stat st;
        return fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? st.st_size : 0;
    }
    bool seek(uint32_t offset, SeekMode mode = SeekSet) {
        if (fd < 0) return fallback.seek(offset, mode);
        if (extent_map.valid()) {
            mapped_pos = (mode == SeekEnd) ? (extent_map.fileSize() + offset) : uint64_t(offset);
            return true;
        }
        return lseek(fd, offset, mode == SeekEnd ? SEEK_END : SEEK_SET) >= 0;
    }
    size_t position() {
        if (fd < 0) return fallback.position();
        if (extent_map.valid()) return static_cast<size_t>(mapped_pos);
        return lseek(fd, 0, SEEK_CUR);
    }
    size_t read(uint8_t *data, size_t n) {
        if (fd < 0) return fallback.read(data, n);
        if (extent_map.valid()) return transferExtentMapped(false, data, n);
        return transfer(false, data, n);
    }
    size_t write(uint8_t *data, size_t n) {
        if (fd < 0) return fallback.write(data, n);
        if (extent_map.valid()) return transferExtentMapped(true, data, n);
        return transfer(true, data, n);
    }
    void flush() {
        if (fd < 0) fallback.flush();
        else if (!extent_map.valid()) fsync(fd);
    }
    void close() {
        extent_map.clear();
        mapped_pos = 0;
        if (fd < 0) fallback.close();
        else { ::close(fd); fd = -1; }
    }
    static void preallocateTransferBuffer() {
        if (!nativeMounted()) return;
        if (packetBusy.test_and_set(std::memory_order_acquire)) return;
        while (!packet && packetSize >= 4096) {
#ifdef DISK_IMAGE_HOST_TEST
            packet = static_cast<uint8_t *>(std::aligned_alloc(alignment, packetSize));
#else
            packet = static_cast<uint8_t *>(heap_caps_aligned_alloc(alignment, packetSize,
                        MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
#endif
            if (!packet) packetSize /= 2;
        }
        packetBusy.clear(std::memory_order_release);
    }
    static void releaseTransferBuffer() {
        if (packetBusy.test_and_set(std::memory_order_acquire)) return;
        free(packet);
        packet = nullptr;
        packetSize = maxPacket;
        packetBusy.clear(std::memory_order_release);
    }
};
