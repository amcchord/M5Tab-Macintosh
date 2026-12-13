/* ESP32 display pipeline: guest writes publish atomic damage; the video task
 * snapshots mode/palette and dirty tiles, expands indexed pixels at the
 * board's PIXEL_SCALE (1x or 2x), adds
 * touch overlays, then writes the shared panel surface. Only a successful
 * cache publication acknowledges damage. Guest writes during rendering remain
 * pending for the next batch. Scanout itself is continuous (single buffer).
 */
#include "dirty_range.h"
#ifdef VIDEO_HOST_TEST
#include "video_test_stubs.h"
#else
#include "sysdeps.h"
#include "cpu_emulation.h"
#include "main.h"
#include "adb.h"
#include "prefs.h"
#include "video.h"
#include "video_defs.h"
#include "automation.h"

#include "board_config.h"
#include "board_display.h"
#include "panel_surface.h"
#include "touch_overlay.h"

// FreeRTOS for dual-core support
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

// Watchdog timer control
#include "esp_task_wdt.h"

// ESP-IDF memory attributes (DRAM_ATTR for internal SRAM placement)
#include "esp_attr.h"

#define DEBUG 1
#include "debug.h"

#endif

#ifndef VIDEO_DIRTY_MARK_NOOP
#define VIDEO_DIRTY_MARK_NOOP 0
#endif

#ifndef VIDEO_MAX_DEPTH_BITS
#define VIDEO_MAX_DEPTH_BITS 8
#endif

#if VIDEO_MAX_DEPTH_BITS == 1
#define MAC_SCREEN_DEPTH VDEPTH_1BIT
#elif VIDEO_MAX_DEPTH_BITS == 2
#define MAC_SCREEN_DEPTH VDEPTH_2BIT
#elif VIDEO_MAX_DEPTH_BITS == 4
#define MAC_SCREEN_DEPTH VDEPTH_4BIT
#elif VIDEO_MAX_DEPTH_BITS == 8
#define MAC_SCREEN_DEPTH VDEPTH_8BIT
#else
#error "VIDEO_MAX_DEPTH_BITS must be 1, 2, 4, or 8"
#endif

// Display configuration is board-specific (see src/board/board_config.h).
// Tab5: 640x360 Mac @ 2x = 1280x720. Waveshare: 640x400 Mac @ 2x = 1280x800.
#define MAC_SCREEN_WIDTH  BOARD_MAC_SCREEN_WIDTH
#define MAC_SCREEN_HEIGHT BOARD_MAC_SCREEN_HEIGHT
#define PIXEL_SCALE       BOARD_PIXEL_SCALE

// Physical display dimensions (post pixel-doubling)
#define DISPLAY_WIDTH     BOARD_DISPLAY_WIDTH
#define DISPLAY_HEIGHT    BOARD_DISPLAY_HEIGHT

// The tile pipeline (indexed push, fallback renderer, DRAM buffer) supports
// PIXEL_SCALE 1 (one-to-one) and 2 (pixel doubling) only.
#if PIXEL_SCALE != 1 && PIXEL_SCALE != 2
#error "PIXEL_SCALE must be 1 or 2"
#endif

// Tile-based dirty tracking. Grid dims come from board_config.h so each
// board gets a 16x(N) grid that tiles its Mac framebuffer exactly.
#define TILE_WIDTH        BOARD_TILE_WIDTH
#define TILE_HEIGHT       BOARD_TILE_HEIGHT
#define TILES_X           BOARD_TILES_X
#define TILES_Y           BOARD_TILES_Y
#define TOTAL_TILES       (TILES_X * TILES_Y)

// Video task configuration
#define VIDEO_TASK_STACK_SIZE  8192
#define VIDEO_TASK_PRIORITY    2
#define VIDEO_TASK_CORE        0  // Run on Core 0, leaving Core 1 for CPU emulation
// Keep cadence aligned with main-thread frame signaling for responsive video.
#if VIDEO_DIRTY_MARK_NOOP
// Full-frame refreshes move far more pixels than sparse tile updates. Keep the
// diagnostic cadence configurable so benchmarks can establish the upper bound
// obtained by removing all guest-write bookkeeping without overwhelming DSI.
#ifndef VIDEO_NOOP_REFRESH_MS
#define VIDEO_NOOP_REFRESH_MS 100
#endif
#define VIDEO_MIN_FRAME_INTERVAL_MS VIDEO_NOOP_REFRESH_MS
#else
#define VIDEO_MIN_FRAME_INTERVAL_MS 45
#endif

// Frame buffer for Mac emulation (CPU writes here)
static uint8 *mac_frame_buffer = NULL;
static uint32 frame_buffer_size = 0;

// Frame synchronization
static portMUX_TYPE frame_spinlock = portMUX_INITIALIZER_UNLOCKED;

// Video task handle
static TaskHandle_t video_task_handle = NULL;
static bool video_task_running = false; // atomic stop flag
static SemaphoreHandle_t video_task_stopped = NULL;
// Lives for the boot session: late automation calls can safely observe exit.
static SemaphoreHandle_t video_capture_mutex = NULL;

// Palette (256 RGB565 entries) - in internal SRAM for fast access during rendering
// This is accessed for every pixel during video conversion
DRAM_ATTR static uint16 palette_rgb565[256];

// Flag to track if palette has changed - avoids unnecessary copies in video task
static bool palette_changed = true; // protected by frame_spinlock
static uint64_t palette_dirty_mask[4] = {0, 0, 0, 0}; // protected by frame_spinlock
static bool pairs_dirty = true;     // video task only: rebuild pairs[] when palette/depth changes

// Dirty tile bitmap - in internal SRAM for fast access during video frame processing
DRAM_ATTR static uint32 dirty_tiles[(TOTAL_TILES + 31) / 32];          // Bitmap of dirty tiles (read by video task)
// One bit per source row. Only the renderer changes these masks, and a
// mask is meaningful only while its tile is pending publication.
static_assert(TILE_HEIGHT < 64, "row runs need a clear sentinel above the tile");
static constexpr uint64_t all_tile_rows = (UINT64_C(1) << TILE_HEIGHT) - 1;
DRAM_ATTR static uint64_t dirty_rows[TOTAL_TILES];


// Write-time dirty tracking bitmap - marked when CPU writes to framebuffer
// This is double-buffered to avoid race conditions between CPU writes and video task reads
DRAM_ATTR static uint32 write_dirty_tiles[(TOTAL_TILES + 31) / 32];    // Tiles dirtied by CPU writes


// Guest frame-buffer stores record damage as one flag byte per span of
// VIDEO_DIRTY_SPAN_PIXELS pixels: 2^video_dirty_shift bytes at the current
// depth, so a span is exactly one tile column wide at every depth. The
// producer stores its pixels, fences, then sets the flag with a plain byte
// store (memory.cpp does this inline for CPU stores); the video task drains
// a word of flags with an atomic swap and maps spans to tiles. No
// read-modify-write is needed on the CPU core. Offsets at or beyond
// video_dirty_limit (below the displayed rows) are not tracked.
#define VIDEO_DIRTY_SPAN_PIXELS 32
#if TILE_WIDTH % VIDEO_DIRTY_SPAN_PIXELS != 0
#error "a damage span must not straddle tiles"
#endif
#define VIDEO_DIRTY_CHUNKS ((MAC_SCREEN_WIDTH * MAC_SCREEN_HEIGHT + VIDEO_DIRTY_SPAN_PIXELS - 1) / VIDEO_DIRTY_SPAN_PIXELS)
#define VIDEO_DIRTY_CHUNK_WORDS ((VIDEO_DIRTY_CHUNKS + 3) / 4)
DRAM_ATTR uint32 video_dirty_chunks[VIDEO_DIRTY_CHUNK_WORDS];
SDATA_ATTR("video_dirty_shift") uint32 video_dirty_shift = 5;
SDATA_ATTR("video_dirty_limit") uint32 video_dirty_limit = 0;

// Protected by frame_spinlock and consumed together with mode and palette.
static bool force_full_update = true;
static int dirty_tile_count = 0;

// When true, the video task suppresses its own frame pushes (even a
// force_full_update one) until Mac OS writes something real into the Mac
// frame buffer. That keeps the classic-Mac pre-boot splash (the tiled
// checkerboard + Happy Mac painted by MacSplash) on screen right up to
// the moment the emulator actually starts drawing, instead of flashing
// solid gray in between. Cleared by the task itself on first real write.
static volatile bool preserve_splash_until_first_write = false;

// Timestamp (millis()) when the preserve-splash gate was armed. Used as a
// safety ceiling so a pathological ROM that keeps writing uniform frames
// can't pin the splash forever - after this window elapses we hand off
// unconditionally. In practice Mac OS paints the 50% gray desktop stipple
// within a few hundred ms, so 5 s is plenty of headroom.
static volatile uint32 preserve_splash_armed_ms = 0;
#define PRESERVE_SPLASH_MAX_MS 5000

// Display dimensions (from BoardDisplay HAL)
static int display_width = 0;
static int display_height = 0;

// Current video state cache - updated on mode switch for fast access during rendering
// These are used by the render loops and dirty tracking to handle different bit depths
static volatile video_depth current_depth = MAC_SCREEN_DEPTH;
static volatile uint32 current_bytes_per_row = MAC_SCREEN_WIDTH;  // Bytes per row in frame buffer
static volatile int current_pixels_per_byte = 1;  // Pixels packed per byte (8=1bit, 4=2bit, 2=4bit, 1=8bit)

// ============================================================================
// Performance profiling counters (lightweight, always enabled)
// ============================================================================
static uint32_t perf_panel_bytes = 0;           // Tile payload submitted in this interval
static volatile uint32_t perf_detect_us = 0;        // Time to detect dirty tiles
static volatile uint32_t perf_render_us = 0;        // Time to render and push frame
static volatile uint32_t perf_frame_count = 0;      // Frames rendered
static volatile uint32_t perf_partial_count = 0;    // Partial updates
static volatile uint32_t perf_full_count = 0;       // Full updates
static volatile uint32_t perf_skip_count = 0;       // Skipped frames (no changes)
static uint32_t perf_palette_noop = 0;              // Palette writes with 0 RGB565 changes
static uint32_t perf_palette_sparse = 0;            // Sparse palette updates without full redraw
static volatile uint32_t perf_last_report_ms = 0;   // Last time stats were printed
#define PERF_REPORT_INTERVAL_MS 30000               // Report every 30 seconds

// Monitor descriptor for ESP32
class ESP32_monitor_desc : public monitor_desc {
public:
    ESP32_monitor_desc(const vector<video_mode> &available_modes, video_depth default_depth, uint32 default_id)
        : monitor_desc(available_modes, default_depth, default_id) {}
    
    virtual void switch_to_current_mode(void);
    virtual void set_palette(uint8 *pal, int num);
    virtual void set_gamma(uint8 *gamma, int num);
};

// Pointer to our monitor
static ESP32_monitor_desc *the_monitor = NULL;

/*
 *  Convert RGB888 to the native little-endian RGB565 layout that
 *  esp_lcd_panel_draw_bitmap() expects (R:5 G:6 B:5 packing). Both
 *  boards now drive their MIPI-DSI panels through the same IDF API,
 *  so a single conversion works everywhere.
 */
static inline uint16 rgb888_to_rgb565(uint8 r, uint8 g, uint8 b)
{
    return (uint16)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

// Caller holds frame_spinlock. The display and capture workers snapshot this
// converted copy; the Mac driver owns the original RGB entries.
static void publishPalette(const uint8 *pal, int num, bool force_full = false)
{
    bool any_changed = false;
    for (int i = 0; i < num && i < 256; ++i, pal += 3) {
        const uint16 c = rgb888_to_rgb565(pal[0], pal[1], pal[2]);
        if (force_full || palette_rgb565[i] != c) {
            palette_rgb565[i] = c;
            palette_dirty_mask[i >> 6] |= (UINT64_C(1) << (i & 63));
            any_changed = true;
        }
    }
    if (force_full) {
        palette_changed = true;
        force_full_update = true;
    } else if (any_changed) {
        palette_changed = true;
    } else {
        perf_palette_noop++;
    }
}

void ESP32_monitor_desc::set_palette(uint8 *pal, int num)
{
    portENTER_CRITICAL(&frame_spinlock);
    publishPalette(pal, num);
    portEXIT_CRITICAL(&frame_spinlock);
}

/*
 *  Set gamma table (same as palette for now)
 */
void ESP32_monitor_desc::set_gamma(uint8 *gamma, int num)
{
    // For indexed modes, gamma is applied through palette
    // For direct modes, we ignore gamma on ESP32 for simplicity
    UNUSED(gamma);
    UNUSED(num);
}

/*
 *  Helper to update the video state cache based on depth
 */
// Called by the emulation task while holding frame_spinlock. Dirty-byte
// producers run on that same task; the renderer/capture copy under the lock.
static void updateVideoStateCache(video_depth depth, uint32 bytes_per_row)
{
    current_depth = depth;
    current_bytes_per_row = bytes_per_row;
    uint32 shift = 5;  // log2(VIDEO_DIRTY_SPAN_PIXELS / pixels per byte)
    switch (depth) {
        case VDEPTH_1BIT: current_pixels_per_byte = 8; shift = 2; break;
        case VDEPTH_2BIT: current_pixels_per_byte = 4; shift = 3; break;
        case VDEPTH_4BIT: current_pixels_per_byte = 2; shift = 4; break;
        default: current_pixels_per_byte = 1; break;
    }
    // A mode change forces a full redraw, so spans recorded under the old
    // geometry cannot be lost; bound the tracked bytes by the flag array.
    uint32 limit = bytes_per_row * MAC_SCREEN_HEIGHT;
    if (limit > ((uint32)VIDEO_DIRTY_CHUNKS << shift)) limit = (uint32)VIDEO_DIRTY_CHUNKS << shift;
    video_dirty_shift = shift;
    video_dirty_limit = limit;
}

// Seed the guest's indexed palette before Mac OS installs its own. Define
// all entries so a later sparse SetEntries also preserves untouched colors.
static void initDefaultPalette(video_depth depth, uint8 *colors)
{
    memset(colors, 0, 256 * 3);
    if (depth == VDEPTH_4BIT) {
        static const uint8 mac16[16][3] = {
            {255, 255, 255},  // 0: White
            {255, 255, 0},    // 1: Yellow
            {255, 102, 0},    // 2: Orange
            {221, 0, 0},      // 3: Red
            {255, 0, 153},    // 4: Magenta
            {51, 0, 153},     // 5: Purple
            {0, 0, 204},      // 6: Blue
            {0, 153, 255},    // 7: Cyan
            {0, 170, 0},      // 8: Green
            {0, 102, 0},      // 9: Dark Green
            {102, 51, 0},     // 10: Brown
            {153, 102, 51},   // 11: Tan
            {187, 187, 187},  // 12: Light Gray
            {136, 136, 136},  // 13: Medium Gray
            {68, 68, 68},     // 14: Dark Gray
            {0, 0, 0}         // 15: Black
        };
        memcpy(colors, mac16, sizeof(mac16));
        return;
    }
    if (depth == VDEPTH_8BIT) {
        // Fallback color cube and gray ramp. Index zero is white, 255 black.
        for (int i = 0; i < 216; ++i) {
            colors[i * 3]     = 255 - (i / 36) * 51;
            colors[i * 3 + 1] = 255 - (i / 6 % 6) * 51;
            colors[i * 3 + 2] = 255 - (i % 6) * 51;
        }
        for (int i = 0; i < 40; ++i)
            memset(colors + (216 + i) * 3, 255 - i * 255 / 39, 3);
        return;
    }
    const int count = depth == VDEPTH_1BIT ? 2 : 4;
    for (int i = 0; i < count; ++i)
        memset(colors + i * 3, 255 - i * 255 / (count - 1), 3);
}

void ESP32_monitor_desc::switch_to_current_mode(void)
{
    const video_mode &mode = get_current_mode();
    initDefaultPalette(mode.depth, palette);
    portENTER_CRITICAL(&frame_spinlock);
    updateVideoStateCache(mode.depth, mode.bytes_per_row);
    publishPalette(palette, 256, true);
    portEXIT_CRITICAL(&frame_spinlock);
    set_mac_frame_base(MacFrameBaseMac);
}

// ============================================================================
// Packed pixel decoding helpers for 1/2/4-bit modes
// ============================================================================

/*
 *  Decode a row of packed pixels to 8-bit palette indices
 *  
 *  In packed modes, multiple pixels are stored per byte:
 *  - 1-bit: 8 pixels per byte, MSB first (bit 7 = leftmost pixel)
 *  - 2-bit: 4 pixels per byte, MSB first (bits 7-6 = leftmost pixel)
 *  - 4-bit: 2 pixels per byte, MSB first (bits 7-4 = leftmost pixel)
 *  - 8-bit: 1 pixel per byte (no decoding needed)
 *  
 *  @param src       Source row in frame buffer (packed)
 *  @param dst       Destination buffer for 8-bit indices (must hold width pixels)
 *  @param width     Number of pixels to decode
 *  @param depth     Current video depth
 */
static void decodePackedRow(const uint8 *src, uint8 *dst, int width, video_depth depth)
{
    switch (depth) {
        case VDEPTH_1BIT: {
            // 8 pixels per byte, MSB first
            for (int x = 0; x < width; x++) {
                int byte_idx = x / 8;
                int bit_idx = 7 - (x % 8);  // MSB first
                dst[x] = (src[byte_idx] >> bit_idx) & 0x01;
            }
            break;
        }
        case VDEPTH_2BIT: {
            // 4 pixels per byte, MSB first
            for (int x = 0; x < width; x++) {
                int byte_idx = x / 4;
                int shift = 6 - ((x % 4) * 2);  // MSB first: 6, 4, 2, 0
                dst[x] = (src[byte_idx] >> shift) & 0x03;
            }
            break;
        }
        case VDEPTH_4BIT: {
            // 2 pixels per byte, MSB first
            for (int x = 0; x < width; x++) {
                int byte_idx = x / 2;
                int shift = (x % 2 == 0) ? 4 : 0;  // MSB first: high nibble, low nibble
                dst[x] = (src[byte_idx] >> shift) & 0x0F;
            }
            break;
        }
        case VDEPTH_8BIT:
        default:
            // Direct copy, no decoding needed
            memcpy(dst, src, width);
            break;
    }
}

/*
 *  Check if a specific tile is marked as dirty
 */
static inline bool isTileDirty(int tile_idx)
{
    return (dirty_tiles[tile_idx / 32] & (1u << (tile_idx % 32))) != 0;
}

static void collectTileRows(uint32 tile, uint64_t rows)
{
    if (!isTileDirty(tile)) {
        dirty_rows[tile] = rows;
        dirty_tiles[tile / 32] |= 1u << (tile % 32);
    } else {
        dirty_rows[tile] |= rows;
    }
}

static void markFullFrame()
{
    for (int tile = 0; tile < TOTAL_TILES; ++tile)
        collectTileRows(tile, all_tile_rows);
    dirty_tile_count = TOTAL_TILES;
}

// Mark only the tile rows that reference an index in changed_mask.
// Returns true if the update is dense enough to warrant a full-frame redraw.
static bool markPaletteDirtyTiles(const uint8 *src_buffer, video_depth depth,
                                  uint32 bpr, const uint64_t changed_mask[4])
{
    if (!src_buffer) return false;
    uint64_t m[4] = {changed_mask[0], changed_mask[1], changed_mask[2], changed_mask[3]};
    int threshold = 32;
    switch (depth) {
        case VDEPTH_1BIT: m[0] &= 0x3ULL;    m[1] = m[2] = m[3] = 0; threshold = 1;  break;
        case VDEPTH_2BIT: m[0] &= 0xFULL;    m[1] = m[2] = m[3] = 0; threshold = 2;  break;
        case VDEPTH_4BIT: m[0] &= 0xFFFFULL; m[1] = m[2] = m[3] = 0; threshold = 8;  break;
        case VDEPTH_8BIT:                                            threshold = 32; break;
        default: return true;
    }
    const int changed_count = __builtin_popcountll(m[0]) + __builtin_popcountll(m[1]) +
                              __builtin_popcountll(m[2]) + __builtin_popcountll(m[3]);
    if (changed_count == 0) return false;
    if (changed_count > threshold) return true;

    for (int ty = 0; ty < TILES_Y; ++ty) {
        const int base_y = ty * TILE_HEIGHT;
        for (int tx = 0; tx < TILES_X; ++tx) {
            const int tile = ty * TILES_X + tx;
            const bool was_dirty = isTileDirty(tile);
            const uint64_t existing = was_dirty ? dirty_rows[tile] : 0;
            if (existing == all_tile_rows) continue;

            uint64_t hit_rows = 0;
            for (int ry = 0; ry < TILE_HEIGHT; ++ry) {
                const uint64_t rbit = UINT64_C(1) << ry;
                if (existing & rbit) continue;
                const uint8 *row_ptr = src_buffer + (uint32)(base_y + ry) * bpr;
                bool hit = false;
                switch (depth) {
                    case VDEPTH_8BIT: {
                        const uint8 *p = row_ptr + tx * TILE_WIDTH;
                        for (int x = 0; x < TILE_WIDTH; ++x) {
                            const uint8 idx = p[x];
                            if ((m[idx >> 6] & (UINT64_C(1) << (idx & 63))) != 0) {
                                hit = true;
                                break;
                            }
                        }
                        break;
                    }
                    case VDEPTH_4BIT: {
                        const uint16 mask16 = (uint16)m[0];
                        const uint8 *p = row_ptr + tx * (TILE_WIDTH / 2);
                        for (int x = 0; x < TILE_WIDTH / 2; ++x) {
                            const uint8 b = p[x];
                            if ((mask16 & ((1u << (b >> 4)) | (1u << (b & 0x0Fu)))) != 0) {
                                hit = true;
                                break;
                            }
                        }
                        break;
                    }
                    case VDEPTH_2BIT: {
                        const uint8 mask4 = (uint8)m[0];
                        const uint8 *p = row_ptr + tx * (TILE_WIDTH / 4);
                        for (int x = 0; x < TILE_WIDTH / 4; ++x) {
                            const uint8 b = p[x];
                            const uint8 used = (uint8)((1u << (b >> 6)) |
                                                       (1u << ((b >> 4) & 3u)) |
                                                       (1u << ((b >> 2) & 3u)) |
                                                       (1u << (b & 3u)));
                            if ((mask4 & used) != 0) {
                                hit = true;
                                break;
                            }
                        }
                        break;
                    }
                    case VDEPTH_1BIT: {
                        const uint8 skip_byte = (m[0] == 1ULL) ? 0xFFu : 0x00u;
                        const uint8 *p = row_ptr + tx * (TILE_WIDTH / 8);
                        for (int x = 0; x < TILE_WIDTH / 8; ++x) {
                            if (p[x] != skip_byte) {
                                hit = true;
                                break;
                            }
                        }
                        break;
                    }
                    default:
                        break;
                }
                if (hit) hit_rows |= rbit;
            }
            if (hit_rows) {
                collectTileRows(tile, hit_rows);
                if (!was_dirty) dirty_tile_count++;
            }
        }
    }
    perf_palette_sparse++;
    return false;
}

static inline void markTileDirtyBit(int tile_idx)
{
    // Every write publishes after the pixels. A producer-side last-tile cache
    // can suppress a write racing the consumer's bitmap exchange.
    __atomic_or_fetch(&write_dirty_tiles[tile_idx / 32],
                      (1u << (tile_idx % 32)), __ATOMIC_RELEASE);
}

static inline void markDirtyChunks(uint32 offset, uint32 size)
{
    // Publish the pixels before the damage flags (see video_dirty_chunks).
    __atomic_thread_fence(__ATOMIC_RELEASE);
    const uint32 limit = video_dirty_limit;
    if (offset >= limit) return;
    if (size > limit - offset) size = limit - offset;
    uint8 *flags = (uint8 *)video_dirty_chunks;
    const uint32 shift = video_dirty_shift;
    const uint32 last = (offset + size - 1) >> shift;
    for (uint32 chunk = offset >> shift; chunk <= last; ++chunk)
        flags[chunk] = 1;
}

/*
 *  Mark frame-buffer bytes dirty at write time. Offsets are bytes into the
 *  Mac frame buffer; the video task converts spans to tiles for the current
 *  depth, so packed-pixel modes need no special handling here.
 */
void VideoMarkDirtyOffset(uint32 offset)
{
#if VIDEO_DIRTY_MARK_NOOP
    UNUSED(offset);
#else
    if (offset < frame_buffer_size) markDirtyChunks(offset, 1);
#endif
}

void VideoMarkDirtyRange(uint32 offset, uint32 size)
{
#if VIDEO_DIRTY_MARK_NOOP
    UNUSED(offset);
    UNUSED(size);
#else
    if (size == 0 || offset >= frame_buffer_size) return;
    if (size > frame_buffer_size - offset) size = frame_buffer_size - offset;
    markDirtyChunks(offset, size);
#endif
}

/*
 *  Mark every tile that intersects a physical-display rectangle dirty.
 *  Used by external code (touch overlay) to force the video task to
 *  redraw a region even when the Mac framebuffer hasn't changed. Takes
 *  physical-display-pixel coordinates and converts them to Mac-tile
 *  indices via the known PIXEL_SCALE.
 */
extern "C" void VideoMarkTilesDirtyRect(int px, int py, int pw, int ph)
{
    if (pw <= 0 || ph <= 0) return;

    // Clamp in wide arithmetic before converting physical coordinates to tiles.
    const int64_t right = (int64_t)px + pw;
    const int64_t bottom = (int64_t)py + ph;
    const int left = px > 0 ? px : 0;
    const int top = py > 0 ? py : 0;
    const int clipped_right = right < DISPLAY_WIDTH ? (int)right : DISPLAY_WIDTH;
    const int clipped_bottom = bottom < DISPLAY_HEIGHT ? (int)bottom : DISPLAY_HEIGHT;
    if (left >= clipped_right || top >= clipped_bottom) return;
    const int mx0 = left / PIXEL_SCALE, my0 = top / PIXEL_SCALE;
    const int mx1 = (clipped_right + PIXEL_SCALE - 1) / PIXEL_SCALE;
    const int my1 = (clipped_bottom + PIXEL_SCALE - 1) / PIXEL_SCALE;

    int tx0 = mx0 / TILE_WIDTH;
    int ty0 = my0 / TILE_HEIGHT;
    int tx1 = (mx1 + TILE_WIDTH  - 1) / TILE_WIDTH;
    int ty1 = (my1 + TILE_HEIGHT - 1) / TILE_HEIGHT;
    if (tx1 > TILES_X) tx1 = TILES_X;
    if (ty1 > TILES_Y) ty1 = TILES_Y;

    for (int ty = ty0; ty < ty1; ++ty) {
        for (int tx = tx0; tx < tx1; ++tx) {
            markTileDirtyBit(ty * TILES_X + tx);
        }
    }

    /* Wake the video task so the redraw happens promptly. */
    VideoSignalFrameReady();
}

/*
 *  Collect write-dirty tiles into the render dirty bitmap and clear write bitmap
 *  Returns the number of dirty tiles
 *  Called at the start of each video frame
 */
static int collectWriteDirtyTiles(uint32 bytes_per_row, int pixels_per_byte, uint32 shift)
{
    constexpr uint32 spans_per_row = MAC_SCREEN_WIDTH / VIDEO_DIRTY_SPAN_PIXELS;
    constexpr uint32 words_per_row = spans_per_row / 4;
    if (spans_per_row % 4 == 0 && TILE_WIDTH == VIDEO_DIRTY_SPAN_PIXELS &&
        MAC_SCREEN_HEIGHT * words_per_row == VIDEO_DIRTY_CHUNK_WORDS &&
        bytes_per_row == (spans_per_row << shift)) {
        // Fast path: each guest row is words_per_row contiguous chunk words,
        // and each flag byte maps directly to one tile column in that row.
        for (int ty = 0; ty < TILES_Y; ++ty) {
            const uint32 tile_row_base = (uint32)ty * TILES_X;
            for (int ry = 0; ry < TILE_HEIGHT; ++ry) {
                const uint32 y = (uint32)ty * TILE_HEIGHT + (uint32)ry;
                uint32 *row_chunks = &video_dirty_chunks[y * words_per_row];
                uint32 any = 0;
                for (uint32 wx = 0; wx < words_per_row; ++wx)
                    any |= __atomic_load_n(&row_chunks[wx], __ATOMIC_RELAXED);
                if (any == 0) continue;
                const uint64_t row_mask = UINT64_C(1) << ry;
                for (uint32 wx = 0; wx < words_per_row; ++wx) {
                    if (__atomic_load_n(&row_chunks[wx], __ATOMIC_RELAXED) == 0) continue;
                    // Acquire pairs with the producers' release fence: pixels written
                    // before a flag was set are visible to the render that follows.
                    const uint32 flags = __atomic_exchange_n(&row_chunks[wx], 0, __ATOMIC_ACQ_REL);
                    const uint32 tile = tile_row_base + wx * 4;
                    if (flags & 0x000000FFu) collectTileRows(tile, row_mask);
                    if (flags & 0x0000FF00u) collectTileRows(tile + 1, row_mask);
                    if (flags & 0x00FF0000u) collectTileRows(tile + 2, row_mask);
                    if (flags & 0xFF000000u) collectTileRows(tile + 3, row_mask);
                }
            }
        }
    } else {
        for (int i = 0; i < VIDEO_DIRTY_CHUNK_WORDS; i++) {
            if (__atomic_load_n(&video_dirty_chunks[i], __ATOMIC_RELAXED) == 0) continue;
            const uint32 flags = __atomic_exchange_n(&video_dirty_chunks[i], 0, __ATOMIC_ACQ_REL);
            for (int byte = 0; byte < 4; ++byte) {
                if (!((flags >> (byte * 8)) & 0xff)) continue;
                const uint32 offset = (uint32)(i * 4 + byte) << shift;
                markDirtyByteRange(offset, 1u << shift, frame_buffer_size,
                                   bytes_per_row, (uint32)pixels_per_byte, MAC_SCREEN_WIDTH,
                                   MAC_SCREEN_HEIGHT, TILE_WIDTH, TILE_HEIGHT,
                                   [](uint32 tile, uint32 first, uint32 end) {
                                       collectTileRows(tile, ((UINT64_C(1) << end) -
                                                              (UINT64_C(1) << first)));
                                   });
            }
        }
    }

    int count = 0;
    for (int i = 0; i < (TOTAL_TILES + 31) / 32; i++) {
        // Tile-granular damage from non-CPU producers (touch overlay).
        uint32 bits = __atomic_exchange_n(&write_dirty_tiles[i], 0, __ATOMIC_ACQUIRE);
        while (bits) {
            const unsigned tile = i * 32 + __builtin_ctz(bits);
            collectTileRows(tile, all_tile_rows);
            bits &= bits - 1;
        }
        count += __builtin_popcount(dirty_tiles[i]);
    }
    return count;
}

// Splash handoff examines actual pixel variation, including stipples packed
// into one byte (0x55 is not a uniform 1-bit image). Use the batch's mode.
static bool frame_is_uniform(const uint8 *src, video_depth depth, uint32 bpr)
{
    int bits = 8;
    if (depth == VDEPTH_1BIT) bits = 1;
    else if (depth == VDEPTH_2BIT) bits = 2;
    else if (depth == VDEPTH_4BIT) bits = 4;
    const uint8 first = src[0] >> (8 - bits);
    uint8 repeated = 0;
    for (int shift = 0; shift < 8; shift += bits) repeated |= first << shift;
    for (uint32 i = 0; i < bpr * MAC_SCREEN_HEIGHT; ++i)
        if (src[i] != repeated) return false;
    return true;
}

/*
 *  Copy a single tile's source data from framebuffer to a snapshot buffer
 *  A concurrent guest write can affect this snapshot; its release dirty bit
 *  guarantees another update. Conversion uses this stable local copy.
 *  
 *  For packed pixel modes, decodes to 8-bit indices in the snapshot buffer.
 *  
 *  @param src_buffer     Mac framebuffer (may be packed or 8-bit)
 *  @param tile_x         Tile column index (0 to TILES_X-1)
 *  @param tile_y         Tile row index (0 to TILES_Y-1)
 *  @param snapshot       Output buffer (TILE_WIDTH * TILE_HEIGHT bytes, always 8-bit indices)
 */
static void snapshotTile(uint8 *src_buffer, int tile_x, int tile_y, uint8 *snapshot,
                         video_depth depth, uint32 bpr)
{
    const int src_start_x = tile_x * TILE_WIDTH;
    const int src_start_y = tile_y * TILE_HEIGHT;
    uint8 *dst = snapshot;
    const uint8 *src_base = src_buffer + (uint32)src_start_y * bpr;

    switch (depth) {
        case VDEPTH_8BIT:
            for (int row = 0; row < TILE_HEIGHT; ++row, src_base += bpr, dst += TILE_WIDTH)
                memcpy(dst, src_base + src_start_x, TILE_WIDTH);
            break;
        case VDEPTH_4BIT:
            for (int row = 0; row < TILE_HEIGHT; ++row, src_base += bpr) {
                const uint8 *s = src_base + (src_start_x >> 1);
                for (int i = 0; i < TILE_WIDTH / 2; ++i) {
                    const uint8 b = s[i];
                    *dst++ = b >> 4;
                    *dst++ = b & 0x0F;
                }
            }
            break;
        case VDEPTH_2BIT:
            for (int row = 0; row < TILE_HEIGHT; ++row, src_base += bpr) {
                const uint8 *s = src_base + (src_start_x >> 2);
                for (int i = 0; i < TILE_WIDTH / 4; ++i) {
                    const uint8 b = s[i];
                    *dst++ = b >> 6;
                    *dst++ = (b >> 4) & 0x03;
                    *dst++ = (b >> 2) & 0x03;
                    *dst++ = b & 0x03;
                }
            }
            break;
        case VDEPTH_1BIT:
            for (int row = 0; row < TILE_HEIGHT; ++row, src_base += bpr) {
                const uint8 *s = src_base + (src_start_x >> 3);
                for (int i = 0; i < TILE_WIDTH / 8; ++i) {
                    const uint8 b = s[i];
                    dst[0] = (b >> 7) & 0x01;
                    dst[1] = (b >> 6) & 0x01;
                    dst[2] = (b >> 5) & 0x01;
                    dst[3] = (b >> 4) & 0x01;
                    dst[4] = (b >> 3) & 0x01;
                    dst[5] = (b >> 2) & 0x01;
                    dst[6] = (b >> 1) & 0x01;
                    dst[7] = b & 0x01;
                    dst += 8;
                }
            }
            break;
        default:
            for (int row = 0; row < TILE_HEIGHT; ++row, src_base += bpr, dst += TILE_WIDTH)
                memcpy(dst, src_base + src_start_x, TILE_WIDTH);
            break;
    }
}

/*
 *  Render a tile from a contiguous snapshot buffer (not from framebuffer)
 *  This ensures we render from consistent data that won't change mid-render.
 *  
 *  @param snapshot        Tile snapshot buffer (TILE_WIDTH * TILE_HEIGHT bytes, contiguous)
 *  @param local_palette   Pre-copied palette for thread safety
 *  @param out_buffer      Output buffer for RGB565 pixels
 */
static void renderTileFromSnapshot(uint8 *snapshot, uint16 *local_palette, uint16 *out_buffer)
{
    // Output geometry follows the board's PIXEL_SCALE: 1x writes one
    // output row with one copy per source pixel; 2x duplicates each pixel
    // into a 2x2 block (two output rows, two copies per pixel). The
    // out_buffer is sized TILE_WIDTH*PIXEL_SCALE x TILE_HEIGHT*PIXEL_SCALE
    // to match exactly.
    const int scale = PIXEL_SCALE;
    const int rows = scale > 1 ? 2 : 1;
    const int tile_pixel_width = TILE_WIDTH * scale;

    uint8 *src = snapshot;
    uint16 *out = out_buffer;

    // Process each row of the Mac tile
    for (int row = 0; row < TILE_HEIGHT; row++) {
        // Output row pointers (the second row is the 2x duplicate)
        uint16 *dst_row0 = out;
        // At 1x keep even the unused pointer inside the output array.
        uint16 *dst_row1 = out + (rows - 1) * tile_pixel_width;

        // Process 4 pixels at a time for better memory bandwidth
        int x = 0;
        for (; x < TILE_WIDTH - 3; x += 4) {
            // Read 4 source pixels at once (32-bit read)
            uint32 src4;
            memcpy(&src4, src, sizeof(src4));
            src += 4;

            // Convert each pixel through palette and write the scaled output
            uint16 c0 = local_palette[src4 & 0xFF];
            uint16 c1 = local_palette[(src4 >> 8) & 0xFF];
            uint16 c2 = local_palette[(src4 >> 16) & 0xFF];
            uint16 c3 = local_palette[(src4 >> 24) & 0xFF];

            if (rows == 1) {
                // 1x: one output row, one copy per pixel.
                dst_row0[0] = c0; dst_row0[1] = c1;
                dst_row0[2] = c2; dst_row0[3] = c3;
            } else {
                // Write to row 0 (2 pixels per source pixel)
                dst_row0[0] = c0; dst_row0[1] = c0;
                dst_row0[2] = c1; dst_row0[3] = c1;
                dst_row0[4] = c2; dst_row0[5] = c2;
                dst_row0[6] = c3; dst_row0[7] = c3;

                // Write to row 1 (duplicate of row 0)
                dst_row1[0] = c0; dst_row1[1] = c0;
                dst_row1[2] = c1; dst_row1[3] = c1;
                dst_row1[4] = c2; dst_row1[5] = c2;
                dst_row1[6] = c3; dst_row1[7] = c3;
            }

            dst_row0 += 4 * scale;
            dst_row1 += 4 * scale;
        }

        // Handle remaining pixels when TILE_WIDTH is not a multiple of 4
        for (; x < TILE_WIDTH; x++) {
            uint16 c = local_palette[*src++];
            if (rows == 1) {
                dst_row0[0] = c;
            } else {
                dst_row0[0] = c; dst_row0[1] = c;
                dst_row1[0] = c; dst_row1[1] = c;
            }
            dst_row0 += scale;
            dst_row1 += scale;
        }

        // Move output pointer by this source row's output rows.
        out += tile_pixel_width * rows;
    }
}

/* Snapshot and convert dirty tiles into the CPU-owned panel framebuffer.
 * Clear the consumer bitmap only after its cache writeback succeeds. */
static void renderAndPushDirtyTiles(uint8 *src_buffer, uint16 *local_palette,
                                    video_depth depth, uint32 bpr)
{
    DRAM_ATTR static uint8 snapshot[TILE_WIDTH * TILE_HEIGHT];
    DRAM_ATTR static uint16 pixels[TILE_WIDTH * PIXEL_SCALE * TILE_HEIGHT * PIXEL_SCALE];
    DRAM_ATTR static uint32 pairs[256];
    static int pairs_bits = 0;
    const int w = TILE_WIDTH * PIXEL_SCALE;
    const int h = TILE_HEIGHT * PIXEL_SCALE;
    bool ok = true;
    int rendered = 0;
    uint32_t bytes = 0;
    int bits = 0;
    switch (depth) {
        case VDEPTH_1BIT: bits = 1; break;
        case VDEPTH_2BIT: bits = 2; break;
        case VDEPTH_4BIT: bits = 4; break;
        case VDEPTH_8BIT: bits = 8; break;
        default: break;
    }
    const bool indexed = bits != 0 && (PIXEL_SCALE == 1 || PIXEL_SCALE == 2);
    if (!BoardDisplay_BeginTiles()) return;
    if (indexed && (pairs_dirty || pairs_bits != bits)) {
        const int count = 1 << bits;
        for (int i = 0; i < count; ++i) {
            // The 2x writer stores one replicated 32-bit pair per source
            // pixel; the 1x writer takes the color in the low halfword.
            pairs[i] = (PIXEL_SCALE == 2) ? (uint32)local_palette[i] * 0x00010001u
                                          : local_palette[i];
        }
        pairs_bits = bits;
        pairs_dirty = false;
    }
    constexpr int dirty_words = (TOTAL_TILES + 31) / 32;
    const uint32_t tile_row_bytes = (uint32_t)w * sizeof(uint16);
    for (int wi = 0; wi < dirty_words; ++wi) {
        uint32 wbits = dirty_tiles[wi];
        while (wbits) {
            const unsigned bit = __builtin_ctz(wbits);
            wbits &= wbits - 1;
            const int tile = wi * 32 + (int)bit;
            if (tile >= TOTAL_TILES) break;
            const int ty = tile / TILES_X;
            const int tx = tile - ty * TILES_X;
            const int dst_x = tx * w;
            const int dst_y = ty * h;
            // Guest writes concurrent with rendering set new damage flags,
            // which stay pending until the next frame's acquire exchange.
            if (indexed && !TouchOverlay_TileCovered(dst_x, dst_y, w, h)) {
                // One pass from the guest frame buffer into the panel.
                uint64_t rows = dirty_rows[tile];
                // A one-row gap costs less to include than another rotated
                // tile submission, particularly for alternating scan lines.
                rows |= (rows << 1) & (rows >> 1);
                const int tile_y = ty * TILE_HEIGHT;
                const int first_pixel = tx * TILE_WIDTH;
                while (rows) {
                    const int first = __builtin_ctzll(rows);
                    const int end = first + __builtin_ctzll(~(rows >> first));
                    const int y = tile_y + first;
                    const int height = (end - first) * PIXEL_SCALE;
                    const uint8 *src = src_buffer + (uint32)y * bpr;
                    bytes += tile_row_bytes * (uint32_t)height;
                    ok = BoardDisplay_PushIndexedTile(dst_x, y * PIXEL_SCALE, w, height, src, bpr,
                                                      bits, first_pixel, pairs) && ok;
                    rows &= UINT64_MAX << end;
                }
            } else {
                bytes += tile_row_bytes * (uint32_t)h;
                snapshotTile(src_buffer, tx, ty, snapshot, depth, bpr);
                renderTileFromSnapshot(snapshot, local_palette, pixels);
                TouchOverlay_CompositeTile(dst_x, dst_y, w, h, pixels);
                ok = BoardDisplay_PushTile(dst_x, dst_y, w, h, pixels) && ok;
            }
            if ((++rendered & 7) == 0) taskYIELD();
        }
    }
    ok = BoardDisplay_EndTiles() && ok;
    perf_panel_bytes += bytes;  // Submitted bytes include retries.
    if (ok) memset(dirty_tiles, 0, sizeof(dirty_tiles));
    
}

/*
 *  Stop the video rendering task
 */
static void stopVideoTask(void)
{
    // Detach notifications before the worker can delete its task handle.
    portENTER_CRITICAL(&frame_spinlock);
    __atomic_store_n(&video_task_running, false, __ATOMIC_RELEASE);
    if (video_task_handle) xTaskNotifyGive(video_task_handle);
    video_task_handle = NULL;
    portEXIT_CRITICAL(&frame_spinlock);
    if (video_task_stopped) {
        // Never free a framebuffer that the renderer may still be reading.
        xSemaphoreTake(video_task_stopped, portMAX_DELAY);
        vSemaphoreDelete(video_task_stopped);
        video_task_stopped = NULL;
    }
}

/*
 *  Report video performance stats periodically
 */
static void reportVideoPerfStats(void)
{
    uint32_t now = millis();
    if (now - perf_last_report_ms >= PERF_REPORT_INTERVAL_MS) {
        perf_last_report_ms = now;
        
        uint32_t total_frames = perf_full_count + perf_partial_count + perf_skip_count;
        if (total_frames > 0 && !AutomationSerialCaptureActive()) {
            Serial.printf("[VIDEO PERF] frames=%u (full=%u partial=%u skip=%u pal_noop=%u pal_sparse=%u)\n",
                          total_frames, perf_full_count, perf_partial_count, perf_skip_count,
                          perf_palette_noop, perf_palette_sparse);
            Serial.printf("[VIDEO PERF] avg: detect=%uus render=%uus panel_bytes=%u\n",
                          perf_detect_us / (total_frames > 0 ? total_frames : 1),
                          perf_render_us / total_frames, perf_panel_bytes);
        }
        
        // Reset counters for next interval
        perf_panel_bytes = 0;
        perf_detect_us = 0;
        perf_render_us = 0;
        perf_frame_count = 0;
        perf_partial_count = 0;
        perf_full_count = 0;
        perf_skip_count = 0;
        perf_palette_noop = 0;
        perf_palette_sparse = 0;
    }
}

// One render attempt. Called only by the video task; failed publication keeps
// the consumer bitmap, while newer producer bits remain independently pending.
static void renderPendingFrame(uint16 *local_palette)
{
    uint32_t t0, t1;

    // Capture a coherent mode and palette for the whole tile batch.
    portENTER_CRITICAL(&frame_spinlock);
    bool full_update = force_full_update;
    force_full_update = false;
    const video_depth frame_depth = current_depth;
    const uint32 frame_bpr = current_bytes_per_row;
    const int frame_pixels_per_byte = current_pixels_per_byte;
    const uint32 frame_dirty_shift = video_dirty_shift;
    bool had_palette_change = false;
    uint64_t pal_changed_mask[4] = {0, 0, 0, 0};
    if (palette_changed) {
        memcpy(local_palette, palette_rgb565, sizeof(palette_rgb565));
        memcpy(pal_changed_mask, palette_dirty_mask, sizeof(pal_changed_mask));
        memset(palette_dirty_mask, 0, sizeof(palette_dirty_mask));
        palette_changed = false;
        pairs_dirty = true;
        had_palette_change = true;
    }
    portEXIT_CRITICAL(&frame_spinlock);

    // Collect dirty tiles from write-time tracking. In full-frame mode,
    // guest writes carry zero tracking overhead; the existing periodic
    // signal makes every tile visible on the next asynchronous refresh.
    t0 = micros();
#if VIDEO_DIRTY_MARK_NOOP
    markFullFrame();
#else
    dirty_tile_count = collectWriteDirtyTiles(frame_bpr, frame_pixels_per_byte, frame_dirty_shift);
    if (!full_update && had_palette_change) {
        if (markPaletteDirtyTiles(mac_frame_buffer, frame_depth, frame_bpr, pal_changed_mask)) {
            full_update = true;
        }
    }
#endif
    t1 = micros();
    perf_detect_us += (t1 - t0);

    if (preserve_splash_until_first_write) {
        const bool timed_out = millis() - preserve_splash_armed_ms >= PRESERVE_SPLASH_MAX_MS;
        if (!timed_out && (dirty_tile_count == 0 ||
            frame_is_uniform(mac_frame_buffer, frame_depth, frame_bpr))) {
            // Keep collected damage; a timeout must work even if the guest
            // never writes again. Handoff always redraws the entire screen.
            perf_skip_count++;
            return;
        }
        preserve_splash_until_first_write = false;
        full_update = true;
    }

    // If force_full_update is set (palette change, first frame), mark ALL tiles dirty
    // This ensures we always use tile mode (faster than streaming mode)
    if (full_update) {
        markFullFrame();
        perf_full_count++;
    }

    // RENDER - always use tile mode (faster than streaming even for full screen)
    if (dirty_tile_count > 0) {
        t0 = micros();
        TouchOverlay_BeginFrame();
        renderAndPushDirtyTiles(mac_frame_buffer, local_palette, frame_depth, frame_bpr);
        t1 = micros();
        perf_render_us += (t1 - t0);

        if (!full_update) perf_partial_count++;
    } else {
        // No tiles dirty, nothing to do!
        perf_skip_count++;
    }

}

/*
 *  Optimized video rendering task - uses WRITE-TIME dirty tracking
 *  
 *  Key optimizations over the old triple-buffer approach:
 *  1. NO frame snapshot copy - we read directly from mac_frame_buffer
 *  2. NO per-frame comparison - dirty tiles are marked at write time by memory.cpp
 *  3. Event-driven with a bounded timeout to drain pending writes
 *  
 *  This eliminates ~230KB memcpy per frame and expensive tile comparisons.
 *  Dirty tracking overhead is spread across actual CPU writes instead of
 *  being a bulk operation every frame.
 */
static void videoRenderTaskOptimized(void *param)
{
    UNUSED(param);
    Serial.println("[VIDEO] Video render task started on Core 0 (write-time dirty tracking)");
    
    // Reconfigure watchdog to be more lenient for video rendering
    // Video frames can take 50-100ms, so we need a longer timeout
    // Also disable panic so it just logs a warning instead of rebooting
    esp_task_wdt_config_t wdt_config = {
        .timeout_ms = 10000,      // 10 second timeout (very generous)
        .idle_core_mask = 0,      // Don't monitor IDLE tasks (they get starved by video)
        .trigger_panic = false    // Don't reboot on timeout, just warn
    };
    esp_task_wdt_reconfigure(&wdt_config);
    Serial.println("[VIDEO] Watchdog reconfigured: 10s timeout, no panic, IDLE not monitored");
    
    // Wait a moment for everything to initialize
    vTaskDelay(pdMS_TO_TICKS(100));
    
    // Local palette copy for thread safety
    uint16 local_palette[256];
    
    // Initialize perf reporting timer
    perf_last_report_ms = millis();
    
    // Bound panel traffic while retaining pending writes between frames.
    // This keeps Core 0 and PSRAM bandwidth available for CPU emulation.
    const TickType_t min_frame_ticks = pdMS_TO_TICKS(VIDEO_MIN_FRAME_INTERVAL_MS);
    TickType_t last_frame_ticks = xTaskGetTickCount();
    
    while (__atomic_load_n(&video_task_running, __ATOMIC_ACQUIRE)) {
        // Note: Watchdog is configured with 10s timeout and no panic,
        // so we don't need to reset it frequently
        
        // Event-driven: wait for frame signal with timeout.
        // Timeout only exists as a safety net; normal rendering is signal-driven.
        ulTaskNotifyTake(pdTRUE, min_frame_ticks);
        // Keep the signal pending until its deadline; timeouts also drain dirty
        // writes, so a notification arriving just too early cannot strand them.
        TickType_t now = xTaskGetTickCount();
        TickType_t elapsed = now - last_frame_ticks;
        if (elapsed < min_frame_ticks) vTaskDelay(min_frame_ticks - elapsed);
        now = xTaskGetTickCount();
        if (!__atomic_load_n(&video_task_running, __ATOMIC_ACQUIRE)) break;

        // The logical framebuffer snapshot is the source of truth for host
        // automation. Avoid competing with its USB compression/transfer task
        // for Core 0 and PSRAM bandwidth during capture/compression. The panel
        // resumes while the immutable snapshot is transferred to the host.
        if (AutomationSerialCaptureActive()) {
            continue;
        }
        
        renderPendingFrame(local_palette);
        
        perf_frame_count++;
        last_frame_ticks = now;
        
        // Report performance stats periodically
        reportVideoPerfStats();
    }
    
    Serial.println("[VIDEO] Video render task exiting");
    xSemaphoreGive(video_task_stopped);
    vTaskDelete(NULL);
}

/*
 *  Initialize video driver
 */
bool VideoInit(bool classic)
{
    Serial.println("[VIDEO] VideoInit starting...");
    
    UNUSED(classic);
    if (mac_frame_buffer) return false;
    if (!video_capture_mutex) video_capture_mutex = xSemaphoreCreateMutex();
    if (!video_capture_mutex) return false;
    
    // Get display dimensions (post-HAL rotation if any)
    display_width  = BoardDisplay_Width();
    display_height = BoardDisplay_Height();
    Serial.printf("[VIDEO] Display size: %dx%d\n", display_width, display_height);
    
    // Verify display size matches our expectations
    if (display_width != DISPLAY_WIDTH || display_height != DISPLAY_HEIGHT) {
        Serial.printf("[VIDEO] WARNING: Expected %dx%d display, got %dx%d\n", 
                      DISPLAY_WIDTH, DISPLAY_HEIGHT, display_width, display_height);
    }
    
    // Allocate Mac frame buffer in PSRAM
    // For 640x360 @ 8-bit = 230,400 bytes
    frame_buffer_size = MAC_SCREEN_WIDTH * MAC_SCREEN_HEIGHT;
    
    mac_frame_buffer = (uint8 *)ps_malloc(frame_buffer_size);
    if (!mac_frame_buffer) {
        Serial.println("[VIDEO] ERROR: Failed to allocate Mac frame buffer in PSRAM!");
        frame_buffer_size = 0;
        return false;
    }
    
    Serial.printf("[VIDEO] Mac frame buffer allocated: %p (%d bytes)\n", mac_frame_buffer, frame_buffer_size);

    // Clear frame buffer to gray
    memset(mac_frame_buffer, 0x80, frame_buffer_size);
    
    // Initialize dirty tracking
    memset(dirty_tiles, 0, sizeof(dirty_tiles));
    memset(write_dirty_tiles, 0, sizeof(write_dirty_tiles));
    memset(video_dirty_chunks, 0, sizeof(video_dirty_chunks));
    // The monitor publishes the initial mode/palette/redraw together.

    // Don't clear the panel here. The MacSplash checkerboard painted at
    // pre-boot stays visible until the 68k actually starts drawing, at
    // which point the video task (below) will push real tiles over it.
    // preserve_splash_until_first_write gates that handoff.
    preserve_splash_until_first_write = true;
    preserve_splash_armed_ms = millis();
    Serial.println("[VIDEO] Splash preserved until first Mac OS write");
    
    // Set up Mac frame buffer pointers
    MacFrameBaseHost = mac_frame_buffer;
    MacFrameSize = frame_buffer_size;
    MacFrameLayout = FLAYOUT_DIRECT;
    
    // Create video mode vector with all supported depths
    // Per Basilisk II rules: lowest depth must be available in all resolutions,
    // and if a resolution has a depth, it must have all lower depths too.
    // We support 1/2/4/8 bit depths at 640x360.
    vector<video_mode> modes;
    video_mode mode;
    mode.x = MAC_SCREEN_WIDTH;
    mode.y = MAC_SCREEN_HEIGHT;
    mode.resolution_id = 0x80;
    mode.user_data = 0;
    
    // Add 1-bit mode (black and white)
    mode.depth = VDEPTH_1BIT;
    mode.bytes_per_row = TrivialBytesPerRow(MAC_SCREEN_WIDTH, VDEPTH_1BIT);  // 80 bytes
    modes.push_back(mode);
    Serial.printf("[VIDEO] Added mode: 1-bit, %d bytes/row\n", mode.bytes_per_row);
    
    // Add packed modes up to the configured maximum. Restricting the mode list
    // is intentional: Mac OS otherwise restores a deeper saved mode at boot.
#if VIDEO_MAX_DEPTH_BITS >= 2
    // Add 2-bit mode (4 colors)
    mode.depth = VDEPTH_2BIT;
    mode.bytes_per_row = TrivialBytesPerRow(MAC_SCREEN_WIDTH, VDEPTH_2BIT);  // 160 bytes
    modes.push_back(mode);
    Serial.printf("[VIDEO] Added mode: 2-bit, %d bytes/row\n", mode.bytes_per_row);
#endif

#if VIDEO_MAX_DEPTH_BITS >= 4
    // Add 4-bit mode (16 colors)
    mode.depth = VDEPTH_4BIT;
    mode.bytes_per_row = TrivialBytesPerRow(MAC_SCREEN_WIDTH, VDEPTH_4BIT);  // 320 bytes
    modes.push_back(mode);
    Serial.printf("[VIDEO] Added mode: 4-bit, %d bytes/row\n", mode.bytes_per_row);
#endif

#if VIDEO_MAX_DEPTH_BITS >= 8
    // Add 8-bit mode (256 colors)
    mode.depth = VDEPTH_8BIT;
    mode.bytes_per_row = TrivialBytesPerRow(MAC_SCREEN_WIDTH, VDEPTH_8BIT);  // 640 bytes
    modes.push_back(mode);
    Serial.printf("[VIDEO] Added mode: 8-bit, %d bytes/row\n", mode.bytes_per_row);
#endif

    // Advertise the selected depth as the monitor default.
    the_monitor = new ESP32_monitor_desc(modes, MAC_SCREEN_DEPTH, 0x80);
    VideoMonitors.push_back(the_monitor);
    
    the_monitor->switch_to_current_mode();
    
    // Start video rendering task on Core 0
    // Use the optimized version that does render + push
    video_task_stopped = xSemaphoreCreateBinary();
    if (!video_task_stopped) {
        VideoExit();
        return false;
    }
    __atomic_store_n(&video_task_running, true, __ATOMIC_RELEASE);
    BaseType_t result = xTaskCreatePinnedToCore(
        videoRenderTaskOptimized,
        "VideoTask",
        VIDEO_TASK_STACK_SIZE,
        NULL,
        VIDEO_TASK_PRIORITY,
        &video_task_handle,
        VIDEO_TASK_CORE
    );
    
    if (result != pdPASS) {
        Serial.println("[VIDEO] ERROR: Failed to start video task!");
        __atomic_store_n(&video_task_running, false, __ATOMIC_RELEASE);
        vSemaphoreDelete(video_task_stopped);
        video_task_stopped = NULL;
        video_task_handle = NULL;
        VideoExit();
        return false;
    } else {
        Serial.printf("[VIDEO] Video task created on Core %d\n", VIDEO_TASK_CORE);
    }
    
    Serial.printf("[VIDEO] Mac frame base: 0x%08X\n", MacFrameBaseMac);
    Serial.printf("[VIDEO] Dirty tracking: %dx%d tiles (%d total)\n", TILES_X, TILES_Y, TOTAL_TILES);
    Serial.println("[VIDEO] VideoInit complete (with dirty tile tracking)");
    
    return true;
}

/*
 *  Deinitialize video driver
 */
void VideoExit(void)
{
    Serial.println("[VIDEO] VideoExit");
    
    // Stop video task first
    stopVideoTask();
    
    // Clear dirty tracking (safety for potential re-init)
    memset(dirty_tiles, 0, sizeof(dirty_tiles));
    memset(write_dirty_tiles, 0, sizeof(write_dirty_tiles));
    memset(video_dirty_chunks, 0, sizeof(video_dirty_chunks));
    
    if (video_capture_mutex) xSemaphoreTake(video_capture_mutex, portMAX_DELAY);
    if (mac_frame_buffer) {
        free(mac_frame_buffer);
        mac_frame_buffer = NULL;
    }
    frame_buffer_size = 0;
    MacFrameBaseHost = NULL;
    MacFrameSize = 0;
    if (video_capture_mutex) xSemaphoreGive(video_capture_mutex);
    
    // Clear monitors vector
    VideoMonitors.clear();
    
    if (the_monitor) {
        delete the_monitor;
        the_monitor = NULL;
    }
}

/*
 *  Signal that a new frame is ready for display
 *  Called from CPU emulation (Core 1) to notify video task (Core 0)
 *  This is non-blocking - CPU emulation continues immediately
 *  
 *  Uses FreeRTOS task notification for event-driven wake-up.
 *  The video task sleeps until notified, saving CPU cycles.
 */
void VideoSignalFrameReady(void)
{
    portENTER_CRITICAL(&frame_spinlock);
    if (video_task_handle) xTaskNotifyGive(video_task_handle);
    portEXIT_CRITICAL(&frame_spinlock);
}

/*
 *  Video refresh - legacy synchronous function
 *  Now just signals the video task instead of doing the work directly
 *  This allows CPU emulation to continue while video task handles rendering
 */
void VideoRefresh(void)
{
    if (!__atomic_load_n(&video_task_running, __ATOMIC_ACQUIRE)) {
        // Fallback: if video task not running, do nothing
        return;
    }
    
    // Signal video task that a new frame is ready
    VideoSignalFrameReady();
}

/*
 *  Set fullscreen mode (no-op on ESP32)
 */
void VideoQuitFullScreen(void)
{
    // No-op
}

/*
 *  Video interrupt handler (60Hz)
 */
void VideoInterrupt(void)
{
    // Input events now signal ADB directly from the input producers.
    // Keep this hook for compatibility but avoid generating synthetic ADB IRQs
    // at 60Hz, which creates extra interrupt churn.
}

/*
 *  Get pointer to frame buffer (the buffer that CPU uses)
 */
uint8 *VideoGetFrameBuffer(void)
{
    return mac_frame_buffer;
}

/*
 *  Get frame buffer size
 */
uint32 VideoGetFrameBufferSize(void)
{
    return frame_buffer_size;
}

/*
 * Take a best-effort, logical-resolution snapshot for host automation.
 *
 * Palette/mode state is copied under the video spinlock. The framebuffer is
 * deliberately not held under a global critical section: copying up to 256 KB
 * from PSRAM with interrupts disabled would disturb USB, audio, and the 60 Hz
 * timer. A guest write that lands during the short row copy can affect that
 * one capture, just as it can on a physical display scanout; the next capture
 * is clean. Packed 1/2/4-bit modes are expanded to palette indices so the host
 * always receives the same simple format.
 */
/*
 *  Diagnostic: compare the physical panel with the guest frame buffer.
 *  Every guest pixel maps to a PIXEL_SCALE x PIXEL_SCALE panel block, read
 *  through the scanout view (the memory the display controller shows) and
 *  checked against the palette color of that guest pixel. Pixels the guest
 *  changes during the scan, or a visible touch overlay, count as
 *  mismatches, so use it on a settled screen.
 */
bool VideoVerifyPanel(uint32 *checked, uint32 *mismatched, int *first_x, int *first_y)
{
    if (!checked || !mismatched || !first_x || !first_y || video_capture_mutex == NULL)
        return false;
    MiniGfx &gfx = BoardDisplay_Gfx();
    const uint16 *panel = gfx.scanoutFb();
    if (!panel) return false;
    xSemaphoreTake(video_capture_mutex, portMAX_DELAY);
    if (!mac_frame_buffer) {
        xSemaphoreGive(video_capture_mutex);
        return false;
    }
    uint16 palette[256];
    portENTER_CRITICAL(&frame_spinlock);
    const video_depth depth = current_depth;
    const uint32 bytes_per_row = current_bytes_per_row;
    memcpy(palette, palette_rgb565, sizeof(palette_rgb565));
    portEXIT_CRITICAL(&frame_spinlock);

    static uint8 row[MAC_SCREEN_WIDTH];
    *checked = 0;
    *mismatched = 0;
    *first_x = *first_y = -1;
    for (int y = 0; y < MAC_SCREEN_HEIGHT; ++y) {
        decodePackedRow(mac_frame_buffer + (uint32)y * bytes_per_row, row, MAC_SCREEN_WIDTH, depth);
        for (int x = 0; x < MAC_SCREEN_WIDTH; ++x) {
            const uint16 expected = palette[row[x]];
            for (int dy = 0; dy < PIXEL_SCALE; ++dy) {
                for (int dx = 0; dx < PIXEL_SCALE; ++dx) {
                    const uint16 actual = readPanelPixel(panel, gfx.panelW(), gfx.panelH(), gfx.flip180(),
                                                         x * PIXEL_SCALE + dx, y * PIXEL_SCALE + dy);
                    ++*checked;
                    if (actual != expected) {
                        if (*mismatched == 0) {
                            *first_x = x;
                            *first_y = y;
                        }
                        ++*mismatched;
                    }
                }
            }
        }
        if ((y & 0x1f) == 0x1f) taskYIELD();
    }
    xSemaphoreGive(video_capture_mutex);
    return true;
}

bool VideoCaptureFrame(uint8 *pixels, uint32 pixel_capacity,
                       uint16 *palette, uint16 *width, uint16 *height)
{
    if (pixels == NULL || palette == NULL || width == NULL || height == NULL ||
        video_capture_mutex == NULL) {
        return false;
    }

    const uint16 capture_width = MAC_SCREEN_WIDTH;
    const uint16 capture_height = MAC_SCREEN_HEIGHT;
    const uint32 required = (uint32)capture_width * capture_height;
    if (pixel_capacity < required) {
        return false;
    }

    xSemaphoreTake(video_capture_mutex, portMAX_DELAY);
    if (!mac_frame_buffer) {
        xSemaphoreGive(video_capture_mutex);
        return false;
    }
    video_depth depth;
    uint32 bytes_per_row;
    portENTER_CRITICAL(&frame_spinlock);
    depth = current_depth;
    bytes_per_row = current_bytes_per_row;
    memcpy(palette, palette_rgb565, sizeof(palette_rgb565));
    portEXIT_CRITICAL(&frame_spinlock);

    for (uint16 y = 0; y < capture_height; ++y) {
        const uint8 *src = mac_frame_buffer + (uint32)y * bytes_per_row;
        uint8 *dst = pixels + (uint32)y * capture_width;
        decodePackedRow(src, dst, capture_width, depth);
        if ((y & 0x1f) == 0x1f) {
            taskYIELD();
        }
    }

    *width = capture_width;
    *height = capture_height;
    xSemaphoreGive(video_capture_mutex);
    return true;
}
