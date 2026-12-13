// Host unit tests for Basilisk II Time Manager (src/basilisk/timer.cpp):
// - 64-slot static TMDesc pool (0 heap allocations in steady state, clean fallback >64)
// - Sub-16ms microsecond & millisecond PrimeTime scheduling via PRECISE_TIMING_ESP32
// - Earliest-deadline arming, cancellation on RmvTime, tmCount remaining time
// - Anti-starvation minimum floor (500 us) against tight PrimeTime(0)/-us loops
// - Drift-free Extended Time Manager (InsXTime / tmWakeUp) periodic re-priming
#include <assert.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <new>
#include <vector>

// Track global heap allocations to prove 0 new/delete calls inside static pool
static int g_heap_allocs = 0;
static int g_heap_frees = 0;
static bool g_track_heap = false;

void *operator new(std::size_t sz) {
    if (g_track_heap) g_heap_allocs++;
    void *p = std::malloc(sz ? sz : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
void operator delete(void *p) noexcept {
    if (p && g_track_heap) g_heap_frees++;
    std::free(p);
}
void operator delete(void *p, std::size_t) noexcept {
    if (p && g_track_heap) g_heap_frees++;
    std::free(p);
}

// Minimal Basilisk II host stubs for compiling src/basilisk/timer.cpp directly
#define PRECISE_TIMING 1
#define PRECISE_TIMING_ESP32 1
#define TIMER_HOST_TEST 1

typedef uint8_t uint8;
typedef int8_t int8;
typedef uint16_t uint16;
typedef int16_t int16;
typedef uint32_t uint32;
typedef int32_t int32;
typedef uint64_t uint64;
typedef int64_t int64;
typedef uint64_t tm_time_t;

enum {
    qLink = 0,
    qType = 4
};

struct M68kRegisters {
    uint32 d[8];
    uint32 a[8];
};

static uint8 g_mac_ram[65536];
static uint64 g_now_us = 1000000ULL;

static inline uint16 ReadMacInt16(uint32 addr) {
    assert(addr + 2 <= sizeof(g_mac_ram));
    return static_cast<uint16>((static_cast<uint16>(g_mac_ram[addr]) << 8) | g_mac_ram[addr + 1]);
}
static inline void WriteMacInt16(uint32 addr, uint16 val) {
    assert(addr + 2 <= sizeof(g_mac_ram));
    g_mac_ram[addr] = static_cast<uint8>(val >> 8);
    g_mac_ram[addr + 1] = static_cast<uint8>(val & 0xff);
}
static inline uint32 ReadMacInt32(uint32 addr) {
    assert(addr + 4 <= sizeof(g_mac_ram));
    return (static_cast<uint32>(g_mac_ram[addr]) << 24) |
           (static_cast<uint32>(g_mac_ram[addr + 1]) << 16) |
           (static_cast<uint32>(g_mac_ram[addr + 2]) << 8) |
           static_cast<uint32>(g_mac_ram[addr + 3]);
}
static inline void WriteMacInt32(uint32 addr, uint32 val) {
    assert(addr + 4 <= sizeof(g_mac_ram));
    g_mac_ram[addr] = static_cast<uint8>(val >> 24);
    g_mac_ram[addr + 1] = static_cast<uint8>(val >> 16);
    g_mac_ram[addr + 2] = static_cast<uint8>(val >> 8);
    g_mac_ram[addr + 3] = static_cast<uint8>(val & 0xff);
}

// Timer arithmetic matching driver_stubs.cpp
void timer_current_time(tm_time_t &t) { t = g_now_us; }
void timer_add_time(tm_time_t &res, tm_time_t a, tm_time_t b) { res = a + b; }
void timer_sub_time(tm_time_t &res, tm_time_t a, tm_time_t b) { res = a - b; }
int timer_cmp_time(tm_time_t a, tm_time_t b) { return (a < b) ? -1 : ((a > b) ? 1 : 0); }
void timer_mac2host_time(tm_time_t &res, int32 mactime) {
    res = (mactime > 0) ? (static_cast<uint64>(mactime) * 1000ULL) : static_cast<uint64>(-mactime);
}
int32 timer_host2mac_time(tm_time_t hosttime) {
    return (hosttime > 0x7fffffffULL) ? static_cast<int32>(hosttime / 1000ULL)
                                      : -static_cast<int32>(hosttime);
}

// Recorded platform esp_timer hook calls
static bool g_timer_inited = false;
static bool g_timer_armed = false;
static uint64 g_armed_delay_us = 0;
static int g_arm_calls = 0;
static int g_cancel_calls = 0;

void timer_esp32_init(void) { g_timer_inited = true; g_timer_armed = false; }
void timer_esp32_exit(void) { g_timer_inited = false; g_timer_armed = false; }
void timer_esp32_arm_once(uint64 delay_us) {
    g_timer_armed = true;
    g_armed_delay_us = delay_us;
    g_arm_calls++;
}
void timer_esp32_cancel(void) {
    g_timer_armed = false;
    g_armed_delay_us = 0;
    g_cancel_calls++;
}

// Recorded guest 68k callbacks
static std::vector<std::pair<uint32, uint32>> g_fired_callbacks;
static std::function<void(uint32, uint32)> g_callback_hook;

void Execute68k(uint32 addr, M68kRegisters *r) {
    g_fired_callbacks.push_back({addr, r->a[1]});
    if (g_callback_hook) {
        g_callback_hook(addr, r->a[1]);
    }
}

#include "timer.h"
#include "../src/basilisk/timer.cpp"

namespace {

uint32 init_tm_task(uint32 base, uint32 callback_addr) {
    std::memset(g_mac_ram + base, 0, 24);
    WriteMacInt32(base + tmAddr, callback_addr);
    return base;
}

void reset_env() {
    g_callback_hook = nullptr;
    g_fired_callbacks.clear();
    std::memset(g_mac_ram, 0, sizeof(g_mac_ram));
    g_now_us = 1000000ULL;
    g_arm_calls = 0;
    g_cancel_calls = 0;
    TimerInit();
}

void test_static_pool_zero_heap_and_fallback() {
    reset_env();
    g_heap_allocs = 0;
    g_heap_frees = 0;
    g_track_heap = true;

    // 2000 cycles of single InsTime/PrimeTime/RmvTime: strictly 0 heap allocations
    for (int i = 0; i < 2000; ++i) {
        uint32 tm = init_tm_task(0x100, 0x2000);
        InsTime(tm, 0xA058);
        PrimeTime(tm, 5);
        RmvTime(tm);
    }
    assert(g_heap_allocs == 0 && g_heap_frees == 0);

    // 64 simultaneous tasks: still strictly 0 heap allocations
    for (int i = 0; i < 64; ++i) {
        uint32 tm = init_tm_task(0x100 + i * 32, 0x2000 + i * 4);
        InsTime(tm, 0xA058);
    }
    assert(g_heap_allocs == 0);

    // 6 additional tasks exceed static 64-slot pool -> clean heap fallback
    for (int i = 64; i < 70; ++i) {
        uint32 tm = init_tm_task(0x100 + i * 32, 0x2000 + i * 4);
        InsTime(tm, 0xA058);
    }
    assert(g_heap_allocs == 6);

    // Removing all 70 frees the 6 heap fallback nodes cleanly (0 leaks)
    for (int i = 0; i < 70; ++i) {
        RmvTime(0x100 + i * 32);
    }
    assert(g_heap_frees == 6);

    // Pool slots are reusable again with 0 heap allocations
    for (int i = 0; i < 64; ++i) {
        uint32 tm = init_tm_task(0x100 + i * 32, 0x2000 + i * 4);
        InsTime(tm, 0xA058);
    }
    assert(g_heap_allocs == 6);
    TimerReset();
    assert(g_heap_frees == 6);
    g_track_heap = false;
}

void test_sub_16ms_earliest_deadline_and_cancellation() {
    reset_env();
    assert(g_timer_inited);

    uint32 tmA = init_tm_task(0x100, 0x1111);
    uint32 tmB = init_tm_task(0x120, 0x2222);
    uint32 tmC = init_tm_task(0x140, 0x3333);
    InsTime(tmA, 0xA058);
    InsTime(tmB, 0xA058);
    InsTime(tmC, 0xA058);

    // Prime A for 10 ms (10000 us)
    PrimeTime(tmA, 10);
    assert(g_timer_armed && g_armed_delay_us == 10000ULL);

    // Prime B for 2 ms (-2000 us negative microseconds) -> becomes earliest!
    PrimeTime(tmB, -2000);
    assert(g_timer_armed && g_armed_delay_us == 2000ULL);

    // Prime C for 20 ms -> later than B, earliest stays 2000 us
    PrimeTime(tmC, 20);
    assert(g_timer_armed && g_armed_delay_us == 2000ULL);

    // Advance 2 ms and fire TimerInterrupt -> ONLY B fires, re-arms for A (8000 us)
    g_now_us += 2000ULL;
    TimerInterrupt();
    assert(g_fired_callbacks.size() == 1);
    assert(g_fired_callbacks[0].first == 0x2222 && g_fired_callbacks[0].second == tmB);
    assert((ReadMacInt16(tmB + qType) & 0x8000) == 0);
    assert((ReadMacInt16(tmA + qType) & 0x8000) != 0);
    assert(g_timer_armed && g_armed_delay_us == 8000ULL);

    // Advance 3 ms and cancel A via RmvTime -> tmCount == -5000, re-arms for C (15000 us)
    g_now_us += 3000ULL;
    RmvTime(tmA);
    assert(static_cast<int32>(ReadMacInt32(tmA + tmCount)) == -5000);
    assert(g_timer_armed && g_armed_delay_us == 15000ULL);

    // Remove remaining active task C -> cancels one-shot timer (zero idle wakeups)
    RmvTime(tmC);
    assert(!g_timer_armed);

    // RmvTime on already-expired task must write tmCount == 0 (no uint64 underflow)
    PrimeTime(tmB, 1);
    g_now_us += 5000ULL;
    RmvTime(tmB);
    assert(static_cast<int32>(ReadMacInt32(tmB + tmCount)) == 0);
    assert(!g_timer_armed);
}

void test_min_delay_floor_anti_starvation() {
    reset_env();
    uint32 tm = init_tm_task(0x200, 0x4444);
    InsTime(tm, 0xA058);

    // PrimeTime(0) and PrimeTime(-50) must clamp to safe >= 500 us floor
    PrimeTime(tm, 0);
    assert(g_timer_armed && g_armed_delay_us >= 500ULL);

    PrimeTime(tm, -50);
    assert(g_timer_armed && g_armed_delay_us >= 500ULL);
}

void test_extended_drift_free_periodic_reprime() {
    reset_env();
    uint32 tm = init_tm_task(0x300, 0x5555);
    // InsXTime trap 0xA458 sets extended bit 0x4000 in qType
    InsTime(tm, 0xA458);
    assert((ReadMacInt16(tm + qType) & 0x4000) != 0);

    PrimeTime(tm, -4000); // T0 + 4000 us
    assert(g_timer_armed && g_armed_delay_us == 4000ULL);

    // Simulate 500 us delivery jitter; callback re-primes for -4000 us
    g_callback_hook = [&](uint32 addr, uint32 task) {
        assert(addr == 0x5555 && task == tm);
        PrimeTime(task, -4000); // Drift-free: T0 + 8000 us -> 3500 us from now!
    };
    g_now_us += 4500ULL;
    TimerInterrupt();
    assert(g_fired_callbacks.size() == 1);
    assert(g_timer_armed && g_armed_delay_us == 3500ULL);
    TimerExit();
    assert(!g_timer_inited);
}

} // namespace

int main() {
    test_static_pool_zero_heap_and_fallback();
    test_sub_16ms_earliest_deadline_and_cancellation();
    test_min_delay_floor_anti_starvation();
    test_extended_drift_free_periodic_reprime();
    std::printf("PASS: Time Manager static pool, esp_timer earliest-deadline, floor, and drift-free periodic tests\n");
    return 0;
}
