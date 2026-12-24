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
    void Tick1s();

private:
    Application() = default;
    static AppState MapXiaozhiState(XiaozhiState state);
    static DoorStatus GetEnrichedStatus();

    AppState state_ = AppState::Idle;
    AppState base_state_ = AppState::Idle;
    int64_t door_event_until_ms_ = 0;
    bool initialized_ = false;
    bool tasks_started_ = false;
};
