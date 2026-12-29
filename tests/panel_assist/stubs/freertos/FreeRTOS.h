#pragma once
// Just enough of FreeRTOS on PC threads to run the panel's music player.
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

using TickType_t = uint32_t;
using BaseType_t = int;
#define pdMS_TO_TICKS(ms) static_cast<TickType_t>(ms)
#define portMAX_DELAY 0xFFFFFFFFU
#define pdTRUE 1
#define pdPASS 1

struct Notifier {
    std::mutex m;
    std::condition_variable cv;
    uint32_t count = 0;
};
using TaskHandle_t = Notifier*;
using SemaphoreHandle_t = std::mutex*;
inline thread_local TaskHandle_t t_self = nullptr;

inline SemaphoreHandle_t xSemaphoreCreateMutex() { return new std::mutex; }
inline int xSemaphoreTake(SemaphoreHandle_t m, TickType_t) { return m->lock(), 1; }
inline void xSemaphoreGive(SemaphoreHandle_t m) { m->unlock(); }

inline void vTaskDelay(TickType_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
inline void vTaskDelete(void*) {}
inline void xTaskNotifyGive(TaskHandle_t t) {
    std::lock_guard<std::mutex> lock(t->m);
    ++t->count;
    t->cv.notify_all();
}
inline uint32_t ulTaskNotifyTake(int, TickType_t ms) {
    std::unique_lock<std::mutex> lock(t_self->m);
    const auto ready = [] { return t_self->count > 0; };
    if (ms == portMAX_DELAY) t_self->cv.wait(lock, ready);
    else t_self->cv.wait_for(lock, std::chrono::milliseconds(ms), ready);
    const uint32_t n = t_self->count;
    t_self->count = 0;
    return n;
}
inline int xTaskCreatePinnedToCoreWithCaps(void (*fn)(void*), const char*, uint32_t, void* arg, int, TaskHandle_t* out,
                                           int, uint32_t) {
    auto* self = new Notifier;
    if (out) *out = self;
    std::thread([=] { t_self = self; fn(arg); }).detach();
    return pdPASS;
}
