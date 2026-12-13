/*
 *  timer_esp32.cpp - Time Manager emulation for ESP32
 *
 *  BasiliskII ESP32 Port
 */

#include "sysdeps.h"
#include "timer.h"
#include "main.h"
#include "cpu_emulation.h"

#ifdef ESP_PLATFORM
#include <esp_timer.h>
#endif

#define DEBUG 0
#include "debug.h"

#ifdef PRECISE_TIMING_ESP32
static esp_timer_handle_t s_tm_esp_timer = nullptr;

static void tm_esp_timer_cb(void *arg)
{
    (void)arg;
    if (SetInterruptFlagIfNew(INTFLAG_TIMER)) {
        TriggerInterrupt();
    }
}

void timer_esp32_init(void)
{
    if (s_tm_esp_timer != nullptr) {
        esp_timer_stop(s_tm_esp_timer);
        return;
    }
    esp_timer_create_args_t args = {};
    args.callback = &tm_esp_timer_cb;
    args.arg = nullptr;
    args.dispatch_method = ESP_TIMER_TASK;
    args.name = "mac_tm";
    args.skip_unhandled_events = true;
    esp_err_t err = esp_timer_create(&args, &s_tm_esp_timer);
    if (err != ESP_OK) {
        Serial.printf("[TIMER] esp_timer_create failed (%d)\n", (int)err);
        s_tm_esp_timer = nullptr;
    } else {
        Serial.println("[TIMER] High-resolution esp_timer Time Manager active (64-slot static pool)");
    }
}

void timer_esp32_exit(void)
{
    if (s_tm_esp_timer != nullptr) {
        esp_timer_stop(s_tm_esp_timer);
        esp_timer_delete(s_tm_esp_timer);
        s_tm_esp_timer = nullptr;
    }
}

void timer_esp32_arm_once(uint64 delay_us)
{
    if (s_tm_esp_timer == nullptr) {
        timer_esp32_init();
        if (s_tm_esp_timer == nullptr) return;
    }
    esp_timer_stop(s_tm_esp_timer);
    esp_timer_start_once(s_tm_esp_timer, delay_us);
}

void timer_esp32_cancel(void)
{
    if (s_tm_esp_timer != nullptr) {
        esp_timer_stop(s_tm_esp_timer);
    }
}
#endif

/*
 *  Return microseconds since boot
 */
uint64 GetTicks_usec(void)
{
    return (uint64)micros();
}

/*
 *  Delay for specified number of microseconds
 */
void Delay_usec(uint64 usec)
{
    if (usec > 0) {
        if (usec > 16000) {
            // For longer delays, use delay() to allow other tasks
            delay(usec / 1000);
        } else {
            delayMicroseconds((uint32_t)usec);
        }
    }
}

/*
 *  Suspend emulator thread, wait for wakeup
 *  (Not used in single-threaded ESP32 implementation)
 */
void idle_wait(void)
{
    // In single-threaded mode, just yield briefly
    yield();
}

/*
 *  Resume execution of emulator thread
 *  (Not used in single-threaded ESP32 implementation)
 */
void idle_resume(void)
{
    // No-op in single-threaded mode
}
