#include "door_relay.h"

#include "door_policy.h"
#include "driver/gpio.h"
#include "esp_log.h"

namespace atoms3r {
namespace {
constexpr const char* kTag = "atom_relay";
}  // namespace

DoorRelay::~DoorRelay() {
  ForceOff();
  if (timer_) {
    esp_timer_delete(timer_);
    timer_ = nullptr;
  }
}

void DoorRelay::TimerCallback(void* arg) {
  auto* self = static_cast<DoorRelay*>(arg);
  if (!self) return;
  const int64_t now_us = esp_timer_get_time();
  if (now_us + 500 >= self->deadline_us_.load()) {
    self->ForceOff();
  }
}

void DoorRelay::WriteLevelLocked(bool on) {
  if (gpio_num_ < 0) return;
  const int level = on ? static_cast<int>(active_level_ ? 1 : 0)
                       : static_cast<int>(active_level_ ? 0 : 1);
  gpio_set_level(static_cast<gpio_num_t>(gpio_num_), level);
  active_.store(on);
}

esp_err_t DoorRelay::SafeConfigurePinLocked(int gpio_num, uint8_t active_level) {
  if (!DoorPolicyManager::IsSafeRelayGpio(gpio_num)) {
    return ESP_ERR_INVALID_ARG;
  }
  const int off_level = active_level ? 0 : 1;
  const gpio_num_t pin = static_cast<gpio_num_t>(gpio_num);

  // Set OFF output latch BEFORE enabling output mode to prevent boot glitch.
  gpio_reset_pin(pin);
  gpio_set_level(pin, off_level);

  gpio_config_t cfg{};
  cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(pin));
  cfg.mode         = GPIO_MODE_OUTPUT;
  cfg.pull_up_en   = GPIO_PULLUP_DISABLE;
  cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
  cfg.intr_type    = GPIO_INTR_DISABLE;

  esp_err_t err = gpio_config(&cfg);
  if (err != ESP_OK) {
    ESP_LOGE(kTag, "gpio_config(%d) failed: %s", gpio_num, esp_err_to_name(err));
    return err;
  }
  gpio_set_level(pin, off_level);
  gpio_num_     = gpio_num;
  active_level_ = active_level ? 1 : 0;
  active_.store(false);
  return ESP_OK;
}

esp_err_t DoorRelay::Init(int gpio_num, uint8_t active_level) {
  if (!mutex_) {
    mutex_ = xSemaphoreCreateMutex();
    if (!mutex_) return ESP_ERR_NO_MEM;
  }

  xSemaphoreTake(mutex_, portMAX_DELAY);
  if (!timer_) {
    esp_timer_create_args_t args{};
    args.callback        = &DoorRelay::TimerCallback;
    args.arg             = this;
    args.dispatch_method = ESP_TIMER_TASK;
    args.name            = "atom_relay_pulse";
    esp_err_t terr = esp_timer_create(&args, &timer_);
    if (terr != ESP_OK) {
      xSemaphoreGive(mutex_);
      return terr;
    }
  }

  esp_err_t err = SafeConfigurePinLocked(gpio_num, active_level);
  deadline_us_.store(0);
  initialized_ = (err == ESP_OK);
  xSemaphoreGive(mutex_);
  return err;
}

esp_err_t DoorRelay::Reconfigure(int gpio_num, uint8_t active_level) {
  if (!DoorPolicyManager::IsSafeRelayGpio(gpio_num)) {
    return ESP_ERR_INVALID_ARG;
  }
  if (!initialized_) {
    return Init(gpio_num, active_level);
  }
  xSemaphoreTake(mutex_, portMAX_DELAY);
  if (timer_) {
    esp_timer_stop(timer_);
  }
  deadline_us_.store(0);
  if (gpio_num_ >= 0 && gpio_num_ != gpio_num) {
    WriteLevelLocked(false);
    gpio_reset_pin(static_cast<gpio_num_t>(gpio_num_));
  }
  esp_err_t err = SafeConfigurePinLocked(gpio_num, active_level);
  xSemaphoreGive(mutex_);
  return err;
}

esp_err_t DoorRelay::Pulse(uint32_t pulse_ms) {
  if (!initialized_ || !mutex_ || !timer_) {
    return ESP_ERR_INVALID_STATE;
  }
  const uint32_t clamped = DoorPolicyManager::ClampPulseMs(pulse_ms);

  xSemaphoreTake(mutex_, portMAX_DELAY);
  esp_timer_stop(timer_);
  const int64_t duration_us = static_cast<int64_t>(clamped) * 1000LL;
  deadline_us_.store(esp_timer_get_time() + duration_us);
  WriteLevelLocked(true);

  esp_err_t err = esp_timer_start_once(timer_, static_cast<uint64_t>(duration_us));
  if (err != ESP_OK) {
    // Safety fallback: never leave relay stuck active if timer fails
    deadline_us_.store(0);
    WriteLevelLocked(false);
  }
  xSemaphoreGive(mutex_);
  return err;
}

esp_err_t DoorRelay::ForceOff() {
  if (!mutex_) {
    if (gpio_num_ >= 0) {
      WriteLevelLocked(false);
    }
    return ESP_OK;
  }
  xSemaphoreTake(mutex_, portMAX_DELAY);
  if (timer_) {
    esp_timer_stop(timer_);
  }
  deadline_us_.store(0);
  WriteLevelLocked(false);
  xSemaphoreGive(mutex_);
  return ESP_OK;
}

}  // namespace atoms3r
