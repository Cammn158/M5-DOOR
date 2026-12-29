#pragma once

#include <stdint.h>

#include "door_service.h"
#include "esp_err.h"
#include "xiaozhi_bridge.h"

enum class AppState : uint8_t {
    Idle = 0,
    Listening = 1,
    Thinking = 2,
    Speaking = 3,
    DoorEvent = 4,
};

class Application {
public:
    static Application& GetInstance();
    esp_err_t Init();
    esp_err_t StartTasks();
    static esp_err_t Run();
    AppState GetState() const;

    void OnDoorEvent(DoorUiEvent evt, const char* actor, const char* detail);
    void OnXiaozhiStateChanged(XiaozhiState state, const char* subtitle);
    void OnXiaozhiEmotionChanged(XiaozhiEmotion emotion);
    void OnXiaozhiToolActivity(const char* tool_name, bool active);
    void NotifyUserInteraction();
    void NotifyManualBrightness(uint8_t percent);
    void RequestSaveBrightness(uint8_t percent);
    void RequestSaveVolume(uint8_t percent);
    void SetHandsFree(bool enabled);
    void SetNameRequired(bool required);
    void SetPhoneMode(bool on);
    void SaveSnakeBest(uint16_t score);
    void GetEffectiveDisplayAudio(uint8_t* out_brightness, uint8_t* out_volume) const;
    void RequestSaveLatchMode(bool enabled);
    void RequestSaveEyesStyle(uint8_t style);
    void ToggleFocusMode(uint32_t duration_sec = 1800);
    void SetFocusMode(bool enabled, uint32_t duration_sec = 1800);
    bool IsFocusModeActive() const;
    uint32_t GetFocusRemainingSec() const;
    void SetAutoNightModeEnabled(bool enabled);
    bool IsNightModeActive() const;
    void Tick1s();

private:
    Application() = default;
    static AppState MapXiaozhiState(XiaozhiState state);
    static DoorStatus GetEnrichedStatus();
    void UpdateNightAndFocus1s();

    AppState state_ = AppState::Idle;
    AppState base_state_ = AppState::Idle;
    int64_t door_event_until_ms_ = 0;
    int64_t focus_until_ms_ = 0;
    bool focus_active_ = false;
    bool auto_night_enabled_ = true;
    bool night_window_active_ = false;
    bool night_dimmed_ = false;
    uint8_t day_brightness_ = 90;
    int64_t night_wake_until_ms_ = 0;
    int pending_save_brightness_ = -1;
    int pending_save_volume_ = -1;
    int pending_save_latch_ = -1;
    int pending_save_eyes_style_ = -1;
    int pending_save_hands_free_ = -1;
    int pending_save_name_required_ = -1;
    int pending_save_phone_mode_ = -1;
    int pending_save_snake_best_ = -1;
    bool initialized_ = false;
    bool tasks_started_ = false;
};
