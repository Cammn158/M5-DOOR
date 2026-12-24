#include "door_schedule.h"

#include <cstdio>
#include <cstring>

#if __has_include("contracts/board_hal.h")
#include "contracts/board_hal.h"
#else
#include "board_hal.h"
#endif

namespace {

bool is_valid_hhmm(uint16_t hhmm) {
    uint16_t hh = hhmm / 100;
    uint16_t mm = hhmm % 100;
    if (hhmm == 2400) {
        return true;
    }
    return (hh <= 23) && (mm <= 59);
}

bool is_valid_tm(const struct tm* t) {
    if (!t) {
        return false;
    }
    return (t->tm_wday >= 0 && t->tm_wday <= 6) &&
           (t->tm_hour >= 0 && t->tm_hour <= 23) &&
           (t->tm_min >= 0 && t->tm_min <= 59) &&
           (t->tm_sec >= 0 && t->tm_sec <= 60) &&
           (t->tm_mon >= 0 && t->tm_mon <= 11) &&
           (t->tm_mday >= 1 && t->tm_mday <= 31);
}

}  // namespace

void door_schedule_set_defaults(DaySchedule out_days[7]) {
    if (!out_days) {
        return;
    }
    // Mon-Sat 07:00 - 22:00 enabled, Sun disabled by default.
    for (int i = 0; i < 6; ++i) {
        out_days[i] = DaySchedule{true, 700, 2200};
    }
    out_days[6] = DaySchedule{false, 800, 1700};
}

bool door_schedule_validate(const DaySchedule days[7]) {
    if (!days) {
        return false;
    }
    for (int i = 0; i < 7; ++i) {
        if (!is_valid_hhmm(days[i].open_hhmm) || !is_valid_hhmm(days[i].close_hhmm)) {
            return false;
        }
    }
    return true;
}

bool door_schedule_eval(const DaySchedule days[7],
                        bool lockdown,
                        const struct tm* now_tm,
                        DaySchedule* out_today) {
    if (!days || !is_valid_tm(now_tm)) {
        if (out_today) {
            *out_today = DaySchedule{false, 0, 0};
        }
        return false;
    }

    int idx = (now_tm->tm_wday + 6) % 7;  // Mon=0 .. Sun=6
    const DaySchedule& today = days[idx];
    if (out_today) {
        *out_today = today;
    }

    if (lockdown || !today.enabled) {
        return false;
    }

    if (today.open_hhmm == today.close_hhmm) {
        return false;
    }

    uint16_t now_hhmm = static_cast<uint16_t>(now_tm->tm_hour * 100 + now_tm->tm_min);
    if (today.open_hhmm < today.close_hhmm) {
        return (now_hhmm >= today.open_hhmm) && (now_hhmm < today.close_hhmm);
    }
    // Overnight schedule (e.g., 22:00 - 06:00)
    return (now_hhmm >= today.open_hhmm) || (now_hhmm < today.close_hhmm);
}

void door_schedule_format_iso(const struct tm* tm_val, char* out_buf, size_t buf_size) {
    if (!out_buf || buf_size == 0) {
        return;
    }
    if (!is_valid_tm(tm_val)) {
        std::snprintf(out_buf, buf_size, "1970-01-01T00:00:00");
        return;
    }
    std::snprintf(out_buf,
                  buf_size,
                  "%04d-%02d-%02dT%02d:%02d:%02d",
                  tm_val->tm_year + 1900,
                  tm_val->tm_mon + 1,
                  tm_val->tm_mday,
                  tm_val->tm_hour,
                  tm_val->tm_min,
                  tm_val->tm_sec);
}

void door_schedule_format_log_ts(const struct tm* tm_val, char* out_buf, size_t buf_size) {
    if (!out_buf || buf_size == 0) {
        return;
    }
    if (!is_valid_tm(tm_val)) {
        std::snprintf(out_buf, buf_size, "1970-01-01 00:00:00");
        return;
    }
    std::snprintf(out_buf,
                  buf_size,
                  "%04d-%02d-%02d %02d:%02d:%02d",
                  tm_val->tm_year + 1900,
                  tm_val->tm_mon + 1,
                  tm_val->tm_mday,
                  tm_val->tm_hour,
                  tm_val->tm_min,
                  tm_val->tm_sec);
}

bool door_schedule_now_allowed(const DaySchedule days[7],
                               bool lockdown,
                               char* out_iso,
                               size_t iso_len,
                               DaySchedule* out_today) {
    struct tm now_tm {};
    esp_err_t err = board_rtc_get(&now_tm);
    if (err != ESP_OK || !is_valid_tm(&now_tm)) {
        if (out_iso && iso_len > 0) {
            std::snprintf(out_iso, iso_len, "1970-01-01T00:00:00");
        }
        if (out_today) {
            *out_today = DaySchedule{false, 0, 0};
        }
        return false;
    }

    if (out_iso && iso_len > 0) {
        door_schedule_format_iso(&now_tm, out_iso, iso_len);
    }
    return door_schedule_eval(days, lockdown, &now_tm, out_today);
}
