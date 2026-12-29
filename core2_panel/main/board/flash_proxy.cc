// Lets tasks whose stack is in PSRAM use the flash.
//
// While the flash is read or written, the ESP32 cannot reach the PSRAM, and ESP-IDF stops the program when the calling
// task has its stack there. The panel (ESP32-S3) does not have this limit, and most of the tasks taken over from it do
// have such a stack: the internal RAM is needed for Wi-Fi and TLS. So their flash calls are carried out by a small task
// with a stack in internal RAM. The linker sends every call here first (--wrap in CMakeLists.txt).
#include "flash_proxy.h"

#include "esp_flash.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "spi_flash_mmap.h"

extern "C" {
esp_err_t __real_esp_flash_read(esp_flash_t*, void*, uint32_t, uint32_t);
esp_err_t __real_esp_flash_write(esp_flash_t*, const void*, uint32_t, uint32_t);
esp_err_t __real_esp_flash_erase_region(esp_flash_t*, uint32_t, uint32_t);
esp_err_t __real_spi_flash_mmap(size_t, size_t, spi_flash_mmap_memory_t, const void**, spi_flash_mmap_handle_t*);
void __real_spi_flash_munmap(spi_flash_mmap_handle_t);
}

namespace {

enum class Op : uint8_t { Read, Write, Erase, Map, Unmap };
struct Job {  // in internal RAM: also read while the PSRAM is out of reach
    Op op;
    esp_flash_t* chip;
    void* data;
    uint32_t address, length;
    spi_flash_mmap_memory_t kind;
    const void* mapped;
    spi_flash_mmap_handle_t handle;
    esp_err_t result;
};

Job s_job;
SemaphoreHandle_t s_turn = nullptr;  // who may fill in s_job
SemaphoreHandle_t s_done = nullptr;
TaskHandle_t s_task = nullptr;

void run(void*) {
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        Job& j = s_job;
        switch (j.op) {
            case Op::Read:  j.result = __real_esp_flash_read(j.chip, j.data, j.address, j.length); break;
            case Op::Write: j.result = __real_esp_flash_write(j.chip, j.data, j.address, j.length); break;
            case Op::Erase: j.result = __real_esp_flash_erase_region(j.chip, j.address, j.length); break;
            case Op::Map:   j.result = __real_spi_flash_mmap(j.address, j.length, j.kind, &j.mapped, &j.handle); break;
            case Op::Unmap: __real_spi_flash_munmap(j.handle); break;
        }
        xSemaphoreGive(s_done);
    }
}

bool needs_proxy() {
    return s_task && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING && !xPortInIsrContext() &&
           esp_ptr_external_ram(__builtin_frame_address(0));
}

Job do_job(const Job& job) {
    xSemaphoreTake(s_turn, portMAX_DELAY);
    s_job = job;
    xTaskNotifyGive(s_task);
    xSemaphoreTake(s_done, portMAX_DELAY);
    const Job done = s_job;
    xSemaphoreGive(s_turn);
    return done;
}

}  // namespace

extern "C" {

esp_err_t __wrap_esp_flash_read(esp_flash_t* chip, void* buffer, uint32_t address, uint32_t length) {
    if (!needs_proxy()) return __real_esp_flash_read(chip, buffer, address, length);
    Job job = {};
    job.op = Op::Read, job.chip = chip, job.data = buffer, job.address = address, job.length = length;
    return do_job(job).result;
}

esp_err_t __wrap_esp_flash_write(esp_flash_t* chip, const void* buffer, uint32_t address, uint32_t length) {
    if (!needs_proxy()) return __real_esp_flash_write(chip, buffer, address, length);
    Job job = {};
    job.op = Op::Write, job.chip = chip, job.data = const_cast<void*>(buffer), job.address = address, job.length = length;
    return do_job(job).result;
}

esp_err_t __wrap_esp_flash_erase_region(esp_flash_t* chip, uint32_t start, uint32_t length) {
    if (!needs_proxy()) return __real_esp_flash_erase_region(chip, start, length);
    Job job = {};
    job.op = Op::Erase, job.chip = chip, job.address = start, job.length = length;
    return do_job(job).result;
}

esp_err_t __wrap_spi_flash_mmap(size_t address, size_t size, spi_flash_mmap_memory_t kind, const void** out,
                                spi_flash_mmap_handle_t* out_handle) {
    if (!needs_proxy()) return __real_spi_flash_mmap(address, size, kind, out, out_handle);
    Job job = {};
    job.op = Op::Map, job.address = address, job.length = size, job.kind = kind;
    job = do_job(job);
    *out = job.mapped;
    *out_handle = job.handle;
    return job.result;
}

void __wrap_spi_flash_munmap(spi_flash_mmap_handle_t handle) {
    if (!needs_proxy()) return __real_spi_flash_munmap(handle);
    Job job = {};
    job.op = Op::Unmap, job.handle = handle;
    do_job(job);
}

}  // extern "C"

esp_err_t flash_proxy_start(void) {
    s_turn = xSemaphoreCreateMutex();
    s_done = xSemaphoreCreateBinary();
    if (!s_turn || !s_done || xTaskCreatePinnedToCore(run, "flash_proxy", 2560, nullptr, 10, &s_task, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
