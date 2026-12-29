#pragma once

#include <cstdint>
#include <string>

namespace atoms3r {

constexpr int      kDefaultRelayGpio        = 2;     // Grove Port A Yellow (M5 Relay Unit U023)
constexpr uint8_t  kDefaultRelayActiveLevel = 1;     // Active HIGH
constexpr uint32_t kDefaultRelayPulseMs     = 3000;  // 3s one-shot pulse
constexpr uint32_t kMinRelayPulseMs         = 300;
constexpr uint32_t kMaxRelayPulseMs         = 10000;
constexpr uint32_t kDefaultFaceCooldownMs   = 5000;
constexpr float    kDefaultFaceMinConf      = 0.58f;
constexpr uint32_t kDefaultFaceDwellMs      = 1500;
constexpr uint32_t kMinFaceDwellMs          = 500;
constexpr uint32_t kMaxFaceDwellMs          = 5000;
constexpr uint8_t  kDefaultMinFacePct       = 25;
constexpr uint8_t  kMinFacePct              = 12;
constexpr uint8_t  kMaxFacePct              = 60;
constexpr int16_t  kDefaultTzOffsetMin      = 420;   // UTC+7 (Asia/Ho_Chi_Minh)

struct AtomDaySchedule {
  bool     enabled    = false;
  uint16_t open_hhmm  = 700;
  uint16_t close_hhmm = 2200;
};

struct AtomDoorPolicy {
  int             relay_gpio         = kDefaultRelayGpio;
  uint8_t         relay_active_level = kDefaultRelayActiveLevel;
  uint32_t        relay_pulse_ms     = kDefaultRelayPulseMs;
  bool            auto_unlock        = true;
  bool            any_face_unlock    = true;
  bool            lockdown           = false;
  uint32_t        cooldown_ms        = kDefaultFaceCooldownMs;
  float           min_conf           = kDefaultFaceMinConf;
  uint32_t        dwell_ms           = kDefaultFaceDwellMs;
  uint8_t         min_face_pct       = kDefaultMinFacePct;
  bool            require_frontal    = true;
  int16_t         tz_offset_min      = kDefaultTzOffsetMin;
  AtomDaySchedule schedule[7];       // 0=Mon .. 6=Sun
};

class DoorPolicyManager {
 public:
  DoorPolicyManager();

  bool LoadFromNvs();
  bool SaveToNvs() const;

  const AtomDoorPolicy& Get() const { return policy_; }
  bool Set(const AtomDoorPolicy& next);

  // Merge fields from a {"cmd":"set_policy",...} JSON string into policy_ and save.
  bool ApplyPolicyJson(const std::string& json_line, std::string& out_err);

  // Evaluate whether face auto-unlock is allowed at the given UTC epoch seconds.
  bool EvaluateSchedule(int64_t utc_epoch_sec,
                        bool time_synced,
                        AtomDaySchedule* out_today = nullptr,
                        std::string* out_iso = nullptr,
                        const char** out_reason = nullptr) const;

  static uint32_t ClampPulseMs(uint32_t pulse_ms);
  static bool IsSafeRelayGpio(int gpio_num);
  static bool ValidateSchedule(const AtomDaySchedule sched[7]);
  static void SetDefaultPolicy(AtomDoorPolicy& out);
  static std::string FormatLocalIso(int64_t utc_epoch_sec, int16_t tz_offset_min);

 private:
  AtomDoorPolicy policy_;
};

}  // namespace atoms3r
