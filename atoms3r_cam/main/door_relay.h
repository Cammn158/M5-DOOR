#pragma once

#include <atomic>
#include <cstdint>

#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

namespace atoms3r {

// Strictly one-shot pulse relay controller for AtomS3R-Cam (Grove Port A).
// Guarantees safe OFF state on boot and automatic OFF after pulse_ms (default 3000ms),
// preventing stuck HIGH/LOW states for self-toggle/momentary door controllers.
class DoorRelay {
 public:
  DoorRelay() = default;
  ~DoorRelay();

  esp_err_t Init(int gpio_num, uint8_t active_level);
  esp_err_t Reconfigure(int gpio_num, uint8_t active_level);

  // Trigger a one-shot pulse of pulse_ms (clamped 300..10000 ms), then auto-OFF.
  esp_err_t Pulse(uint32_t pulse_ms);

  // Immediately stop timer and force relay to OFF level.
  esp_err_t ForceOff();

  bool IsActive() const { return active_.load(); }
  int GpioNum() const { return gpio_num_; }
  uint8_t ActiveLevel() const { return active_level_; }

 private:
  static void TimerCallback(void* arg);
  void WriteLevelLocked(bool on);
  esp_err_t SafeConfigurePinLocked(int gpio_num, uint8_t active_level);

  SemaphoreHandle_t  mutex_        = nullptr;
  esp_timer_handle_t timer_        = nullptr;
  int                gpio_num_     = -1;
  uint8_t            active_level_ = 1;
  std::atomic<bool>  active_{false};
  std::atomic<int64_t> deadline_us_{0};
  bool               initialized_  = false;
};

}  // namespace atoms3r
