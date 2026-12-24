#pragma once

#include <stdint.h>

#include "door_service.h"
#include "esp_err.h"
#include "xiaozhi_bridge.h"

enum class AppState {
    Idle = 0,
    Listening = 1,
    Speaking = 2,
    DoorEvent = 3,
};

class Application {
public:
    static Application& GetInstance();
    static esp_err_t Run();

    esp_err_t Init();
    esp_err_t StartTasks();

    AppState GetState() const;
    static DoorStatus GetEnrichedStatus();

    void OnDoorEvent(DoorUiEvent evt, const char* actor, const char* detail);
    void OnXiaozhiStateChanged(XiaozhiState state, const char* subtitle);
    void Tick1s();

private:
    Application() = default;
    ~Application() = default;
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    static AppState MapXiaozhiState(XiaozhiState state);

    AppState state_ = AppState::Idle;
    AppState base_state_ = AppState::Idle;
    int64_t door_event_until_ms_ = 0;
    bool initialized_ = false;
    bool tasks_started_ = false;
};
