#include <array>
#include <atomic>
#include <iostream>
#include <limits>
#include <random>
#include "esp_cache.h"
#include "board_display_surface.h"
#include "panel_surface.h"
#define VIDEO_HOST_TEST
#include "../src/basilisk/video_esp32.cpp"
#include "../src/basilisk/video.cpp"

// Guest stores record 32-pixel spans: one tile at every depth.
static constexpr int kSpanTiles = 1;
static int collect() { return collectWriteDirtyTiles(current_bytes_per_row, current_pixels_per_byte, video_dirty_shift); }


static std::mt19937 rng(582913);

static void test_ranges()
{
    for (uint32 ppb : {1u, 2u, 4u, 8u}) for (uint32 height : {360u, 400u})
        for (uint32 padding : {0u, 4u}) {
            const uint32 stride = 640 / ppb + padding, capacity = 640 * height;
            for (int trial = 0; trial < 1000; ++trial) {
                uint32 offset = rng() % capacity, length = rng() % 12000;
                if (trial == 0) { offset = 0; length = UINT32_MAX; }
                std::array<uint64_t, 160> actual{}, expected{};
                markDirtyByteRange(offset, length, capacity, stride, ppb, 640, height,
                    40, 40, [&](uint32 tile, uint32 first, uint32 end) {
                        assert(tile < 160 && first < end && end <= 40);
                        actual[tile] |= ((UINT64_C(1) << (end - first)) - 1) << first;
                    });
                const uint64_t end = std::min(uint64_t(capacity), uint64_t(offset) + length);
                for (uint64_t b = offset; b < end && b / stride < height; ++b)
                    for (uint32 p = 0; p < ppb; ++p) {
                        const uint32 x = (b % stride) * ppb + p;
                        if (x < 640) expected[(b / stride / 40) * 16 + x / 40] |= UINT64_C(1) << (b / stride % 40);
                    }
                assert(actual == expected);
            }
        }
}

static void test_rotation()
{
    for (int pw : {720, 800}) for (bool flip : {false, true}) {
        std::vector<uint16> actual(pw * 1280, 0xdead), expected = actual;
        for (int trial = 0; trial < 100; ++trial) {
            int w = 1 + rng() % 140, h = 1 + rng() % 100;
            int x = rng() % (1281 - w), y = rng() % (pw + 1 - h);
            std::vector<uint16> pixels(w * h);
            for (auto &v : pixels) v = rng();
            assert(writePanelTile(actual.data(), pw, 1280, flip, x, y, w, h, pixels.data()));
            for (int r = 0; r < h; ++r) for (int c = 0; c < w; ++c) {
                int px = flip ? y + r : pw - 1 - y - r;
                int py = flip ? 1279 - x - c : x + c;
                expected[py * pw + px] = pixels[r * w + c];
            }
            assert(actual == expected);
        }
        assert(!writePanelTile(actual.data(), pw, 1280, flip, 1270, 0, 80, 80, actual.data()));
        assert(!writePanelTile(actual.data(), pw, 1280, flip, -1, 0, 1, 1, actual.data()));
        assert(actual == expected);
    }
}

// The fused indexed path must equal unpacking and pixel doubling followed by
// writePanelTile, at every packed depth and source alignment.
static void test_indexed_rotation()
{
    std::vector<uint32_t> pairs(256);
    std::vector<uint16> palette(256);
    for (int i = 0; i < 256; ++i) { palette[i] = rng(); pairs[i] = palette[i] * 0x00010001u; }
    for (int bits : {1, 2, 4, 8}) for (int pw : {720, 800}) for (bool flip : {false, true}) {
        std::vector<uint16> actual(pw * 1280, 0xdead), expected = actual;
        for (int trial = 0; trial < 60; ++trial) {
            const int sw = 1 + rng() % 70, sh = 1 + rng() % 50, first = rng() % 40;
            const int stride = ((first + sw) * bits + 7) / 8 + rng() % 5;
            const int w = sw * 2, h = sh * 2;
            const int x = rng() % (1281 - w), y = 2 * (rng() % ((pw - h) / 2 + 1));
            std::vector<uint8> src(stride * sh);
            for (auto &v : src) v = rng();
            std::vector<uint16> doubled(w * h);
            for (int r = 0; r < h; ++r) for (int c = 0; c < w; ++c) {
                const int bit = (first + c / 2) * bits;
                const int index = (src[(r / 2) * stride + bit / 8] >> (8 - bits - bit % 8)) & ((1 << bits) - 1);
                doubled[r * w + c] = palette[index];
            }
            assert(writePanelTile(expected.data(), pw, 1280, flip, x, y, w, h, doubled.data()));
            assert(writePanelIndexedTile2x(actual.data(), pw, 1280, flip, x, y, w, h,
                                           src.data(), stride, bits, first, pairs.data()));
            assert(actual == expected);
        }
        assert(!writePanelIndexedTile2x(actual.data(), pw, 1280, flip, 1270, 0, 80, 80,
                                        nullptr, 40, bits, 0, pairs.data()));
        assert(!writePanelIndexedTile2x(actual.data(), pw, 1280, flip, 0, 1, 80, 80,
                                        (const uint8 *)actual.data(), 40, bits, 0, pairs.data()));
        assert(!writePanelIndexedTile2x(actual.data(), pw, 1280, flip, 0, 0, 80, 80,
                                        (const uint8 *)actual.data(), 40, 3, 0, pairs.data()));
        assert(actual == expected);
    }
}

// The 1x indexed path must equal unpacking (no doubling) followed by
// writePanelTile, at every packed depth, alignment, and odd/even geometry.
static void test_indexed_1x()
{
    std::vector<uint32_t> pairs(256);
    std::vector<uint16> palette(256);
    for (int i = 0; i < 256; ++i) { palette[i] = rng(); pairs[i] = palette[i] * 0x00010001u; }
    for (int bits : {1, 2, 4, 8}) for (int pw : {360, 400}) for (bool flip : {false, true}) {
        std::vector<uint16> actual(pw * 1280, 0xdead), expected = actual;
        for (int trial = 0; trial < 60; ++trial) {
            const int sw = 1 + rng() % 70, sh = 1 + rng() % 50, first = rng() % 40;
            const int stride = ((first + sw) * bits + 7) / 8 + rng() % 5;
            const int x = rng() % (1281 - sw), y = rng() % (pw + 1 - sh);
            std::vector<uint8> src(stride * sh);
            for (auto &v : src) v = rng();
            std::vector<uint16> unpacked(sw * sh);
            for (int r = 0; r < sh; ++r) for (int c = 0; c < sw; ++c) {
                const int bit = (first + c) * bits;
                const int index = (src[r * stride + bit / 8] >> (8 - bits - bit % 8)) & ((1 << bits) - 1);
                unpacked[r * sw + c] = palette[index];
            }
            assert(writePanelTile(expected.data(), pw, 1280, flip, x, y, sw, sh, unpacked.data()));
            assert(writePanelIndexedTile1x(actual.data(), pw, 1280, flip, x, y, sw, sh,
                                           src.data(), stride, bits, first, pairs.data()));
            assert(actual == expected);
        }
        // Odd w/h/y are valid at 1x (no even-geometry requirement).
        const uint8_t src1 = 0xA5;
        const uint16_t probe = palette[(src1 >> (8 - bits)) & ((1 << bits) - 1)];
        assert(writePanelTile(expected.data(), pw, 1280, flip, 3, pw - 5, 1, 1, &probe));
        assert(writePanelIndexedTile1x(actual.data(), pw, 1280, flip, 3, pw - 5, 1, 1,
                                       &src1, 40, bits, 0, pairs.data()));
        assert(actual == expected);
        assert(!writePanelIndexedTile1x(actual.data(), pw, 1280, flip, 1270, 0, 80, 80,
                                        nullptr, 40, bits, 0, pairs.data()));
        assert(!writePanelIndexedTile1x(actual.data(), pw, 1280, flip, 0, pw, 80, 80,
                                        (const uint8 *)actual.data(), 40, bits, 0, pairs.data()));
        assert(!writePanelIndexedTile1x(actual.data(), pw, 1280, flip, 0, 0, 80, 80,
                                        (const uint8 *)actual.data(), 40, 3, 0, pairs.data()));
        assert(actual == expected);
    }
}

// An indexed tile must fit inside each declared source row. Otherwise the
// last row reads beyond an exactly sized framebuffer (ASan regression).
static void test_indexed_source_bounds()
{
    uint16_t panel[32 * 32];
    std::fill(std::begin(panel), std::end(panel), 0xbeef);
    const uint8_t source[1] = {0xA5};
    uint32_t pairs[256] = {};
    for (int bits : {1, 2, 4, 8}) for (bool flip : {false, true}) {
        const int width = 8 / bits;
        assert(!writePanelIndexedTile1x(panel, 32, 32, flip, 0, 0, width + 1, 1,
                                       source, 1, bits, 0, pairs));
        assert(!writePanelIndexedTile1x(panel, 32, 32, flip, 0, 0, 1, 1,
                                       source, 1, bits, width, pairs));
        assert(!writePanelIndexedTile2x(panel, 32, 32, flip, 0, 0, 2 * (width + 1), 2,
                                       source, 1, bits, 0, pairs));
        assert(!writePanelIndexedTile2x(panel, 32, 32, flip, 0, 0, 2, 2,
                                       source, 1, bits, width, pairs));
        assert(!writePanelIndexedTile1x(panel, 32, 32, flip, 0, 0, 1, 1,
                                       source, 0, bits, 0, pairs));
        assert(std::all_of(std::begin(panel), std::end(panel), [](uint16_t p) { return p == 0xbeef; }));
    }
}

static bool refWriteIndexed(uint16_t *fb, int pw, int ph, bool flip,
                            int x, int y, int w, int h, int scale,
                            const uint8_t *src, uint32_t stride,
                            int bits, int first_pixel, const uint32_t *pairs)
{
    if (!fb || !src || !pairs || w <= 0 || h <= 0 ||
        (scale == 2 && ((w | h | y | pw) & 1)) ||
        (bits != 1 && bits != 2 && bits != 4 && bits != 8) || first_pixel < 0 ||
        x < 0 || y < 0 || x > ph - w || y > pw - h) return false;
    const int sw = w / scale;
    const int sh = h / scale;
    if (((uint64_t)first_pixel + sw) * bits > (uint64_t)stride * 8) return false;
    const uint32_t mask = (1u << bits) - 1;
    for (int r = 0; r < sh; ++r) {
        for (int c = 0; c < sw; ++c) {
            const uint64_t bit = ((uint64_t)first_pixel + c) * (uint32_t)bits;
            const int idx = (src[(size_t)r * stride + (bit >> 3)] >> (8 - bits - (bit & 7))) & mask;
            const uint16_t color = (uint16_t)(pairs[idx] & 0xFFFFu);
            for (int dy = 0; dy < scale; ++dy) {
                for (int dx = 0; dx < scale; ++dx) {
                    const int lx = x + c * scale + dx;
                    const int ly = y + r * scale + dy;
                    const int px = flip ? ly : pw - 1 - ly;
                    const int py = flip ? ph - 1 - lx : lx;
                    fb[py * pw + px] = color;
                }
            }
        }
    }
    return true;
}

static void test_indexed_exhaustive_and_large()
{
    std::vector<uint32_t> pairs(256);
    for (int i = 0; i < 256; ++i) {
        const uint16_t c = (uint16_t)rng();
        pairs[i] = c * 0x00010001u;
    }

    // Exact-fit source buffers across chunk boundaries, single-row fast path,
    // all sub-byte first_pixel alignments, odd 1x geometry, and 2-byte-aligned fb.
    for (int bits : {1, 2, 4, 8}) {
        const int ppb = 8 / bits;
        for (bool flip : {false, true}) {
            for (int sw : {1, 3, 7, 8, 9, 17, 31, 32, 33, 65}) {
                for (int sh : {1, 2, 5, 39, 40, 41, 81}) {
                    for (int off_idx = 0; off_idx < 2; ++off_idx) {
                        const int first = (off_idx == 0) ? (sw % ppb) : (ppb + (sh % ppb) + 1);
                        const int row_bytes = ((first + sw) * bits + 7) / 8;
                        const int stride = row_bytes + (sh & 1);
                        const size_t exact_bytes = (size_t)(sh - 1) * stride + (size_t)row_bytes;
                        std::vector<uint8_t> src(exact_bytes);
                        for (auto &v : src) v = (uint8_t)rng();

                        // 2x check (aligned fb and 2-byte-aligned fb)
                        {
                            const int pw = 200, ph = 200;
                            const int w = sw * 2, h = sh * 2;
                            const int x = 3, y = 4;
                            std::vector<uint16_t> raw_actual(pw * ph + 1, 0xbeef);
                            std::vector<uint16_t> raw_ref = raw_actual;
                            const int fb_off = (sw & 1); // test both 4-aligned and 2-aligned fb
                            assert(writePanelIndexedTile2x(raw_actual.data() + fb_off, pw, ph, flip,
                                                           x, y, w, h, src.data(), stride, bits,
                                                           first, pairs.data()));
                            assert(refWriteIndexed(raw_ref.data() + fb_off, pw, ph, flip,
                                                   x, y, w, h, 2, src.data(), stride, bits,
                                                   first, pairs.data()));
                            assert(raw_actual == raw_ref);
                        }

                        // 1x check (odd pw, odd y, odd/even h, 2-byte-aligned fb)
                        {
                            const int pw = 101, ph = 101;
                            const int x = 5, y = 3;
                            std::vector<uint16_t> raw_actual(pw * ph + 1, 0xbeef);
                            std::vector<uint16_t> raw_ref = raw_actual;
                            const int fb_off = (sh & 1);
                            assert(writePanelIndexedTile1x(raw_actual.data() + fb_off, pw, ph, flip,
                                                           x, y, sw, sh, src.data(), stride, bits,
                                                           first, pairs.data()));
                            assert(refWriteIndexed(raw_ref.data() + fb_off, pw, ph, flip,
                                                   x, y, sw, sh, 1, src.data(), stride, bits,
                                                   first, pairs.data()));
                            assert(raw_actual == raw_ref);
                        }
                    }
                }
            }
        }
    }

    // Large full-screen tiles (640x360 at 1x and 2x; 640x400 at 2x).
    for (int bits : {1, 2, 4, 8}) {
        for (bool flip : {false, true}) {
            const int sw = 640, sh = 360;
            const int first = 3;
            const int stride = ((first + sw) * bits + 7) / 8 + 3;
            std::vector<uint8_t> src((size_t)stride * sh);
            for (auto &v : src) v = (uint8_t)rng();

            // 1x full 640x360
            {
                std::vector<uint16_t> actual(360 * 640, 0x1111), ref = actual;
                assert(writePanelIndexedTile1x(actual.data(), 360, 640, flip, 0, 0, sw, sh,
                                               src.data(), stride, bits, first, pairs.data()));
                assert(refWriteIndexed(ref.data(), 360, 640, flip, 0, 0, sw, sh, 1,
                                       src.data(), stride, bits, first, pairs.data()));
                assert(actual == ref);
            }
            // 2x full 640x360 -> 1280x720
            {
                std::vector<uint16_t> actual(720 * 1280, 0x2222), ref = actual;
                assert(writePanelIndexedTile2x(actual.data(), 720, 1280, flip, 0, 0, sw * 2, sh * 2,
                                               src.data(), stride, bits, first, pairs.data()));
                assert(refWriteIndexed(ref.data(), 720, 1280, flip, 0, 0, sw * 2, sh * 2, 2,
                                       src.data(), stride, bits, first, pairs.data()));
                assert(actual == ref);
            }
        }
    }

    // Invalid argument / overflow / boundary error checks (must return false and leave panel untouched).
    std::vector<uint16_t> panel(64 * 64, 0xdead);
    const std::vector<uint16_t> untouched = panel;
    uint8_t src_ok[64] = {};
    assert(!writePanelIndexedTile2x(nullptr, 64, 64, false, 0, 0, 4, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, 0, 4, 4, nullptr, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, 0, 4, 4, src_ok, 8, 8, 0, nullptr));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, 0, 0, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, 0, 4, 0, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, 0, 3, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, 0, 4, 3, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 63, 64, false, 0, 0, 4, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, -1, 0, 4, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, -2, 4, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 62, 0, 4, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, 62, 4, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, 0, 4, 4, src_ok, 8, 8, -1, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, 0, 4, 4, src_ok, 8, 8, INT32_MAX, pairs.data()));
    assert(!writePanelIndexedTile2x(panel.data(), 64, 64, false, 0, 0, 4, 4, src_ok, 8, 5, 0, pairs.data()));
    assert(!writePanelIndexedTile1x(nullptr, 64, 64, false, 0, 0, 4, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile1x(panel.data(), 64, 64, false, 0, 0, 4, 4, nullptr, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile1x(panel.data(), 64, 64, false, 0, 0, 4, 4, src_ok, 8, 8, 0, nullptr));
    assert(!writePanelIndexedTile1x(panel.data(), 64, 64, false, 0, 0, 4, 4, src_ok, 8, 8, -1, pairs.data()));
    assert(!writePanelIndexedTile1x(panel.data(), 64, 64, false, 0, 0, 4, 4, src_ok, 8, 8, INT32_MAX, pairs.data()));
    assert(!writePanelIndexedTile1x(panel.data(), 64, 64, false, 61, 0, 4, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile1x(panel.data(), 64, 64, false, 0, 61, 4, 4, src_ok, 8, 8, 0, pairs.data()));
    assert(!writePanelIndexedTile1x(panel.data(), 64, 64, false, 0, 0, 4, 4, src_ok, 8, 16, 0, pairs.data()));
    assert(panel == untouched);
}

// renderTileFromSnapshot must fill exactly the scale-sized buffer that
// renderAndPushDirtyTiles allocates; a 2x-hardwired expansion would overflow
// it at PIXEL_SCALE 1 (caught by ASan) and underfill it at 2x.
static void test_render_snapshot()
{
    const int scale = PIXEL_SCALE;
    std::vector<uint8> snapshot(TILE_WIDTH * TILE_HEIGHT);
    std::vector<uint16> palette(256);
    std::vector<uint16> out(TILE_WIDTH * scale * TILE_HEIGHT * scale);
    for (auto &v : snapshot) v = rng();
    for (auto &v : palette) v = rng();
    renderTileFromSnapshot(snapshot.data(), palette.data(), out.data());
    for (int y = 0; y < TILE_HEIGHT; ++y)
        for (int x = 0; x < TILE_WIDTH; ++x)
            for (int dy = 0; dy < scale; ++dy)
                for (int dx = 0; dx < scale; ++dx)
                    assert(out[(y * scale + dy) * TILE_WIDTH * scale + x * scale + dx] ==
                           palette[snapshot[y * TILE_WIDTH + x]]);
}

static void assert_panel(const std::vector<uint16> &panel, const std::vector<uint8> &guest,
                         video_depth depth, bool flip)
{
    const int bits = 1 << depth, ppb = 8 / bits, stride = MAC_SCREEN_WIDTH / ppb;
    for (int y = 0; y < MAC_SCREEN_HEIGHT; ++y) for (int x = 0; x < MAC_SCREEN_WIDTH; ++x) {
        int index = (guest[y * stride + x / ppb] >> (8 - bits * (x % ppb + 1))) & ((1 << bits) - 1);
        for (int dy = 0; dy < PIXEL_SCALE; ++dy) for (int dx = 0; dx < PIXEL_SCALE; ++dx) {
            const int lx = x * PIXEL_SCALE + dx, ly = y * PIXEL_SCALE + dy;
            const int px = flip ? ly : DISPLAY_HEIGHT - 1 - ly;
            const int py = flip ? DISPLAY_WIDTH - 1 - lx : lx;
            assert(panel[py * DISPLAY_HEIGHT + px] == palette_rgb565[index]);
        }
    }
}

static void test_pipeline()
{
    std::vector<uint16> panel(DISPLAY_WIDTH * DISPLAY_HEIGHT);
    std::vector<uint8> guest(MAC_SCREEN_WIDTH * MAC_SCREEN_HEIGHT);
    assert(!BoardDisplay_BeginTiles());
    assert(!BoardDisplay_AttachSurface(panel.data(), 1, 1));
    assert(BoardDisplay_AttachSurface(panel.data(), DISPLAY_HEIGHT, DISPLAY_WIDTH));
    auto &gfx = BoardDisplay_Gfx();
    BoardDisplay_Present();

    // A draw during cache writeback must still trigger another flush.
    gfx.drawPixel(0, 0, 0x1234);
    const int before = cache_calls;
    cache_hook = [&] { gfx.drawPixel(1, 0, 0x5678); };
    BoardDisplay_Present(); BoardDisplay_Present(); BoardDisplay_Present();
    assert(cache_calls == before + 2);
    gfx.drawPixel(0, 0, 0);
    cache_result = -1; BoardDisplay_Present();
    cache_result = ESP_OK; BoardDisplay_Present();
    assert(cache_calls == before + 4);

    mac_frame_buffer = guest.data(); frame_buffer_size = guest.size();
    preserve_splash_until_first_write = false;
    uint16 local_palette[256] = {};
    vector<video_mode> modes;
    for (auto depth : {VDEPTH_1BIT, VDEPTH_2BIT, VDEPTH_4BIT, VDEPTH_8BIT})
        modes.push_back({MAC_SCREEN_WIDTH, MAC_SCREEN_HEIGHT, 0x80, depth,
                         TrivialBytesPerRow(MAC_SCREEN_WIDTH, depth), 0});
    ESP32_monitor_desc monitor(modes, VDEPTH_1BIT, 0x80);
    assert(monitor.driver_open() == noErr);
    constexpr uint32 param = 0x200, dce = 0x300, table = 0x3000;
    auto setDepth = [&](video_depth depth) {
        WriteMacInt16(param + csMode, monitor.depth_to_apple_mode(depth));
        WriteMacInt16(param + csPage, 0);
        assert(monitor.driver_control(cscSetMode, param, dce) == noErr);
    };
    for (bool flip : {false, true}) for (auto depth : {VDEPTH_8BIT, VDEPTH_1BIT, VDEPTH_2BIT, VDEPTH_4BIT}) {
        gfx.setFlip180(flip);
        for (auto &v : guest) v = rng();
        setDepth(depth);
        assert(palette_changed);
        renderPendingFrame(local_palette);
        assert_panel(panel, guest, depth, flip);
        assert(collect() == 0);
        // GetEntries reads the same initial colors that reached scanout.
        const int colors = palette_size(depth);
        WriteMacInt32(param + csTable, table);
        WriteMacInt16(param + csStart, 0);
        WriteMacInt16(param + csCount, colors - 1);
        assert(monitor.driver_status(cscGetEntries, param) == noErr);
        for (int i = 0; i < colors; ++i) {
            const uint32 rgb = table + 8 * i + 2;
            assert(rgb888_to_rgb565(ReadMacInt16(rgb) >> 8, ReadMacInt16(rgb + 2) >> 8,
                                    ReadMacInt16(rgb + 4) >> 8) == local_palette[i]);
        }
        assert(local_palette[0] == 0xffff && local_palette[colors - 1] == 0);
        // Reset gamma, then change only entry 1 via an indexed SetEntries call.
        const std::vector<uint16> initial_colors(local_palette, local_palette + colors);
        WriteMacInt32(param + csGTable, 0);
        assert(monitor.driver_control(cscSetGamma, param, dce) == noErr);
        WriteMacInt32(param + csTable, table);
        WriteMacInt16(param + csStart, 0xffff);
        WriteMacInt16(param + csCount, 0);
        WriteMacInt16(table, 1);
        WriteMacInt16(table + 2, 0xffff);
        WriteMacInt16(table + 4, 0);
        WriteMacInt16(table + 6, 0);
        assert(monitor.driver_control(cscSetEntries, param, dce) == noErr);
        renderPendingFrame(local_palette);
        for (int i = 0; i < colors; ++i)
            assert(local_palette[i] == (i == 1 ? 0xf800 : initial_colors[i]));
        assert_panel(panel, guest, depth, flip);

        // A changed row inside one tile writes just that scaled stripe.
        const int offset = current_bytes_per_row * (TILE_HEIGHT - 1);
        guest[offset] ^= 0xff;
        VideoMarkDirtyOffset(offset);
        const uint32 before_bytes = perf_panel_bytes;
        renderPendingFrame(local_palette);
        assert(perf_panel_bytes - before_bytes == TILE_WIDTH * PIXEL_SCALE * PIXEL_SCALE * 2);
        assert_panel(panel, guest, depth, flip);
        // Non-adjacent changes in one tile skip intervening clean bands.
        // Rows 30-34 cross the 32-bit boundary on the ESP32-P4.
        for (int row : {0, 2, 30, 31, 32, 34, 39}) {
            const int address = row * current_bytes_per_row;
            guest[address] ^= 0xff;
            VideoMarkDirtyOffset(address);
        }
        const uint32 before_runs = perf_panel_bytes;
        renderPendingFrame(local_palette);
        // Rows 1 and 33 are the two one-row gaps included with their bands.
        assert(perf_panel_bytes - before_runs == 9 * TILE_WIDTH * PIXEL_SCALE * PIXEL_SCALE * 2);
        assert_panel(panel, guest, depth, flip);
        // Removing an overlay invalidates its whole tile even with sparse guest damage.
        VideoMarkDirtyOffset(offset);
        VideoMarkTilesDirtyRect(0, 0, 1, 1);
        const uint32 before_overlay = perf_panel_bytes;
        renderPendingFrame(local_palette);
        assert(perf_panel_bytes - before_overlay == TILE_WIDTH * TILE_HEIGHT * PIXEL_SCALE * PIXEL_SCALE * 2);
        // An overlay forces the full snapshot/render/push path at every depth.
        test_overlay_covered = true;
        test_overlay_composites = 0;
        force_full_update = true;
        renderPendingFrame(local_palette);
        assert(test_overlay_composites == TOTAL_TILES);
        assert_panel(panel, guest, depth, flip);
        test_overlay_covered = false;
        // A long partial write crosses many tiles and several tile rows.
        std::fill(guest.begin() + 39, guest.begin() + 16000, 0);
        VideoMarkDirtyRange(39, 16000 - 39);
        renderPendingFrame(local_palette);
        assert_panel(panel, guest, depth, flip);
        // Palette-only changes must redraw all pixels with no framebuffer writes.
        uint8 rgb[768]; for (auto &v : rgb) v = rng();
        monitor.set_palette(rgb, 256);
        renderPendingFrame(local_palette);
        assert_panel(panel, guest, depth, flip);

        // No-op palette write (identical RGB888) must submit 0 panel bytes and 0 full redraws.
        {
            const uint32 bytes_before = perf_panel_bytes;
            const uint32 full_before = perf_full_count;
            monitor.set_palette(rgb, 256);
            renderPendingFrame(local_palette);
            assert(perf_panel_bytes == bytes_before);
            assert(perf_full_count == full_before);
            assert_panel(panel, guest, depth, flip);
        }

        // Sub-RGB565-LSB delta (different RGB888, identical RGB565) must submit 0 panel bytes.
        {
            uint8 rgb_sub[768];
            for (int i = 0; i < 256; ++i) {
                rgb_sub[i * 3 + 0] = (uint8)((rgb[i * 3 + 0] & 0xF8u) | ((rgb[i * 3 + 0] ^ 0x07u) & 0x07u));
                rgb_sub[i * 3 + 1] = (uint8)((rgb[i * 3 + 1] & 0xFCu) | ((rgb[i * 3 + 1] ^ 0x03u) & 0x03u));
                rgb_sub[i * 3 + 2] = (uint8)((rgb[i * 3 + 2] & 0xF8u) | ((rgb[i * 3 + 2] ^ 0x07u) & 0x07u));
            }
            const uint32 bytes_before = perf_panel_bytes;
            const uint32 full_before = perf_full_count;
            monitor.set_palette(rgb_sub, 256);
            renderPendingFrame(local_palette);
            assert(perf_panel_bytes == bytes_before);
            assert(perf_full_count == full_before);
            assert_panel(panel, guest, depth, flip);
        }

        // Sparse palette update: place one pixel with index 1 in a uniform index-0 screen.
        // Changing only index 1 must redraw only that single tile-row (no full redraw)
        // and produce a bit-exact panel framebuffer.
        {
            std::fill(guest.begin(), guest.end(), 0);
            const int bits = 1 << depth;
            const int ppb = 8 / bits;
            const int target_row = TILE_HEIGHT + 3;
            const int target_col_byte = (TILE_WIDTH * 2) / ppb;
            const int target_off = target_row * current_bytes_per_row + target_col_byte;
            guest[target_off] = (uint8)(1u << (8 - bits)); // single pixel of index 1
            VideoMarkDirtyRange(0, current_bytes_per_row * MAC_SCREEN_HEIGHT);
            renderPendingFrame(local_palette);
            assert_panel(panel, guest, depth, flip);

            // Change index 1 to a guaranteed-different RGB565 color
            rgb[3] ^= 0xF8u;
            rgb[4] ^= 0xFCu;
            rgb[5] ^= 0xF8u;
            const uint32 bytes_before = perf_panel_bytes;
            const uint32 full_before = perf_full_count;
            monitor.set_palette(rgb, 256);
            renderPendingFrame(local_palette);
            assert(perf_full_count == full_before);
            assert(perf_panel_bytes - bytes_before ==
                   (uint32)(TILE_WIDTH * PIXEL_SCALE * PIXEL_SCALE * 2));
            assert_panel(panel, guest, depth, flip);

            // Change an unused palette index (index 2 in 2/4/8-bit, or index 1 when cleared):
            // must submit 0 panel bytes while updating local_palette.
            if (colors > 2) {
                rgb[6] ^= 0xF8u;
                const uint32 unused_before = perf_panel_bytes;
                const uint32 unused_full = perf_full_count;
                monitor.set_palette(rgb, 256);
                renderPendingFrame(local_palette);
                assert(perf_panel_bytes == unused_before);
                assert(perf_full_count == unused_full);
                assert_panel(panel, guest, depth, flip);
            }

            // Sparse palette update with overlay active must still produce exact pixels.
            test_overlay_covered = true;
            test_overlay_composites = 0;
            rgb[3] ^= 0xF8u;
            monitor.set_palette(rgb, 256);
            renderPendingFrame(local_palette);
            assert(test_overlay_composites == 1);
            assert_panel(panel, guest, depth, flip);
            test_overlay_covered = false;
        }
    }
    VideoMarkTilesDirtyRect(INT32_MAX, INT32_MAX, INT32_MAX, INT32_MAX);
    assert(collect() == 0);
    VideoMarkTilesDirtyRect(-10, -10, 11, 11);
    assert(collect() == 1);
    setDepth(VDEPTH_8BIT); renderPendingFrame(local_palette);
    // A failed batch must retain old damage and merge the next write.
    guest[0] ^= 0xff; VideoMarkDirtyOffset(0);
    cache_result = -1; renderPendingFrame(local_palette);
    assert(collect() == kSpanTiles);
    const int last_row = (TILE_HEIGHT - 1) * current_bytes_per_row;
    guest[last_row] ^= 0xff; VideoMarkDirtyOffset(last_row);
    guest[80] ^= 0xff; VideoMarkDirtyOffset(80);
    const uint32 before_retry = perf_panel_bytes;
    cache_result = ESP_OK; renderPendingFrame(local_palette);
    assert(perf_panel_bytes - before_retry == 3 * TILE_WIDTH * PIXEL_SCALE * PIXEL_SCALE * 2);
    assert(collect() == 0);
    assert_panel(panel, guest, VDEPTH_8BIT, true);
    // Writes to the same tile after collection cannot be collapsed away.
    VideoMarkDirtyOffset(0); assert(collect() == kSpanTiles);
    renderPendingFrame(local_palette);
    VideoMarkDirtyOffset(0); assert(collect() == kSpanTiles);
    // A write during publication remains pending for the next batch.
    cache_hook = [&] { guest[0] ^= 0xff; VideoMarkDirtyOffset(0); };
    renderPendingFrame(local_palette);
    assert(collect() == kSpanTiles);
    renderPendingFrame(local_palette);
    assert_panel(panel, guest, VDEPTH_8BIT, true);

    // No guest writes at all: splash still has a real timeout.
    preserve_splash_until_first_write = true; preserve_splash_armed_ms = 0;
    test_ms = 100; setDepth(VDEPTH_8BIT);
    std::fill(guest.begin(), guest.end(), 0);
    renderPendingFrame(local_palette); assert(preserve_splash_until_first_write);
    test_ms = PRESERVE_SPLASH_MAX_MS;
    renderPendingFrame(local_palette); assert(!preserve_splash_until_first_write);
    assert_panel(panel, guest, VDEPTH_8BIT, true);
    // Packed monochrome stipples contain real content even if all bytes match.
    preserve_splash_until_first_write = true; preserve_splash_armed_ms = test_ms;
    setDepth(VDEPTH_1BIT); std::fill(guest.begin(), guest.end(), 0x55);
    VideoMarkDirtyRange(0, current_bytes_per_row * MAC_SCREEN_HEIGHT);
    renderPendingFrame(local_palette); assert(!preserve_splash_until_first_write);
    assert_panel(panel, guest, VDEPTH_1BIT, true);

    mac_frame_buffer = nullptr; frame_buffer_size = 0;
}

static void test_lifecycle()
{
    fail_task_create = true;
    assert(!VideoInit(false));
    assert(!mac_frame_buffer && !MacFrameBaseHost && MacFrameSize == 0 && !video_task_stopped);
    fail_task_create = false;
    fail_semaphore_after = 0; // completion semaphore allocation
    assert(!VideoInit(false));
    assert(!mac_frame_buffer && !video_task_stopped);
    assert(VideoInit(false));
    assert(!VideoInit(false)); // never replace an active renderer's framebuffer
    // Hold a capture lease while teardown waits for the worker and then capture.
    xSemaphoreTake(video_capture_mutex, portMAX_DELAY);
    std::atomic<bool> exited{false};
    std::thread exit([&] { VideoExit(); exited = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    assert(!exited && mac_frame_buffer);
    VideoSignalFrameReady(); // detached handle is safe during teardown
    xSemaphoreGive(video_capture_mutex);
    exit.join(); joinTasks();
    assert(exited && !mac_frame_buffer && !MacFrameBaseHost && MacFrameSize == 0);
    uint8 pixel; uint16 palette[256], width, height;
    assert(!VideoCaptureFrame(&pixel, 1, palette, &width, &height));
    // Non-emulator clients may still call the capture API after exit.
    std::vector<uint8> pixels(MAC_SCREEN_WIDTH * MAC_SCREEN_HEIGHT);
    assert(!VideoCaptureFrame(pixels.data(), pixels.size(), palette, &width, &height));
}

int main()
{
    test_ranges(); test_rotation(); test_indexed_rotation(); test_indexed_1x();
    test_indexed_source_bounds(); test_indexed_exhaustive_and_large();
    test_render_snapshot(); test_pipeline(); test_lifecycle();
    puts("PASS: randomized damage, panel rotation, 2x/1x indexed tiles, scaled renderer, "
         "production tile/palette pipeline, retries, splash and lifecycle");
}
