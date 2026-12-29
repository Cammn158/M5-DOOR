#pragma once

#include "contracts/assist_bridge.h"

// Covers everything while an alarm or reminder rings; a tap anywhere silences it.
void screen_alarm_update(const AssistView* view);
bool screen_alarm_is_open(void);
