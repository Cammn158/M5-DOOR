#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#if __has_include("contracts/door_service.h")
#include "contracts/door_service.h"
#else
#include "door_service.h"
#endif

// Schedule array convention: index 0=Mon, 1=Tue, 2=Wed, 3=Thu, 4=Fri, 5=Sat, 6=Sun.
// Mapped from struct tm::tm_wday (0=Sun..6=Sat) via (tm_wday + 6) % 7.

void door_schedule_set_defaults(DaySchedule out_days[7]);
bool door_schedule_validate(const DaySchedule days[7]);
bool door_schedule_eval(const DaySchedule days[7],
                        bool lockdown,
                        const struct tm* now_tm,
                        DaySchedule* out_today);
bool door_schedule_now_allowed(const DaySchedule days[7],
                               bool lockdown,
                               char* out_iso,
                               size_t iso_len,
                               DaySchedule* out_today);
void door_schedule_format_iso(const struct tm* tm_val, char* out_buf, size_t buf_size);
void door_schedule_format_log_ts(const struct tm* tm_val, char* out_buf, size_t buf_size);
