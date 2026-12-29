#include "door_policy.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "nvs.h"

namespace atoms3r {
namespace {

constexpr const char* kNvsNs      = "atom_door";
constexpr const char* kNvsKey     = "pol_v1";
constexpr uint32_t    kPolicyMagic   = 0x41544D50U;  // "ATMP"
constexpr uint32_t    kPolicyVersion = 3;

struct PersistedPolicy {
  uint32_t       magic;
  uint32_t       version;
  AtomDoorPolicy policy;
};

bool IsValidHhmm(uint16_t hhmm) {
  if (hhmm == 2400) return true;
  const uint16_t hh = hhmm / 100;
  const uint16_t mm = hhmm % 100;
  return (hh <= 23) && (mm <= 59);
}

void SkipWs(const std::string& s, size_t& pos) {
  while (pos < s.size() &&
         (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
    ++pos;
  }
}

bool ParseJsonStr(const std::string& s, size_t& pos, std::string& out) {
  out.clear();
  if (pos >= s.size() || s[pos] != '"') return false;
  ++pos;
  while (pos < s.size()) {
    char c = s[pos++];
    if (c == '"') return true;
    if (c == '\\') {
      if (pos >= s.size()) return false;
      char esc = s[pos++];
      switch (esc) {
        case '"':  out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/':  out.push_back('/'); break;
        case 'n':  out.push_back('\n'); break;
        case 'r':  out.push_back('\r'); break;
        case 't':  out.push_back('\t'); break;
        default:   out.push_back(esc); break;
      }
    } else {
      out.push_back(c);
    }
  }
  return false;
}

bool ParseNumber(const std::string& s, size_t& pos, double& out) {
  SkipWs(s, pos);
  if (pos >= s.size()) return false;
  const size_t start = pos;
  if (s[pos] == '-') ++pos;
  bool has_digit = false;
  while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
    ++pos;
    has_digit = true;
  }
  if (!has_digit) return false;
  if (pos < s.size() && s[pos] == '.') {
    ++pos;
    while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
  }
  if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
    ++pos;
    if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
    while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
  }
  const std::string tok = s.substr(start, pos - start);
  char* endp = nullptr;
  out = std::strtod(tok.c_str(), &endp);
  return endp != nullptr && *endp == '\0' && std::isfinite(out);
}

bool ParseBool(const std::string& s, size_t& pos, bool& out) {
  SkipWs(s, pos);
  if (s.compare(pos, 4, "true") == 0) {
    pos += 4;
    out = true;
    return true;
  }
  if (s.compare(pos, 5, "false") == 0) {
    pos += 5;
    out = false;
    return true;
  }
  return false;
}

bool SkipAnyValue(const std::string& s, size_t& pos);

bool SkipComposite(const std::string& s, size_t& pos, char open_c, char close_c) {
  if (pos >= s.size() || s[pos] != open_c) return false;
  ++pos;
  SkipWs(s, pos);
  if (pos < s.size() && s[pos] == close_c) {
    ++pos;
    return true;
  }
  while (pos < s.size()) {
    if (open_c == '{') {
      std::string k;
      if (!ParseJsonStr(s, pos, k)) return false;
      SkipWs(s, pos);
      if (pos >= s.size() || s[pos] != ':') return false;
      ++pos;
    }
    if (!SkipAnyValue(s, pos)) return false;
    SkipWs(s, pos);
    if (pos >= s.size()) return false;
    if (s[pos] == close_c) {
      ++pos;
      return true;
    }
    if (s[pos] != ',') return false;
    ++pos;
    SkipWs(s, pos);
  }
  return false;
}

bool SkipAnyValue(const std::string& s, size_t& pos) {
  SkipWs(s, pos);
  if (pos >= s.size()) return false;
  if (s[pos] == '"') {
    std::string dummy;
    return ParseJsonStr(s, pos, dummy);
  }
  if (s[pos] == '{') return SkipComposite(s, pos, '{', '}');
  if (s[pos] == '[') return SkipComposite(s, pos, '[', ']');
  if (s.compare(pos, 4, "true") == 0) { pos += 4; return true; }
  if (s.compare(pos, 5, "false") == 0) { pos += 5; return true; }
  if (s.compare(pos, 4, "null") == 0) { pos += 4; return true; }
  double num = 0;
  return ParseNumber(s, pos, num);
}

bool ParseScheduleArray(const std::string& s, size_t& pos, AtomDaySchedule out[7]) {
  SkipWs(s, pos);
  if (pos >= s.size() || s[pos] != '[') return false;
  ++pos;
  SkipWs(s, pos);

  int idx = 0;
  while (pos < s.size() && idx < 7) {
    if (s[pos] != '[') return false;
    ++pos;
    SkipWs(s, pos);

    // Element 0: enabled (bool or 0/1)
    bool en = false;
    if (s[pos] == 't' || s[pos] == 'f') {
      if (!ParseBool(s, pos, en)) return false;
    } else {
      double v = 0;
      if (!ParseNumber(s, pos, v)) return false;
      en = (v != 0.0);
    }
    SkipWs(s, pos);
    if (pos >= s.size() || s[pos] != ',') return false;
    ++pos;

    double open_v = 0;
    if (!ParseNumber(s, pos, open_v)) return false;
    SkipWs(s, pos);
    if (pos >= s.size() || s[pos] != ',') return false;
    ++pos;

    double close_v = 0;
    if (!ParseNumber(s, pos, close_v)) return false;
    SkipWs(s, pos);
    if (pos >= s.size() || s[pos] != ']') return false;
    ++pos;

    if (open_v < 0 || open_v > 2400 || close_v < 0 || close_v > 2400) return false;
    out[idx].enabled    = en;
    out[idx].open_hhmm  = static_cast<uint16_t>(std::lround(open_v));
    out[idx].close_hhmm = static_cast<uint16_t>(std::lround(close_v));
    ++idx;

    SkipWs(s, pos);
    if (pos >= s.size()) return false;
    if (s[pos] == ']') {
      ++pos;
      break;
    }
    if (s[pos] != ',') return false;
    ++pos;
    SkipWs(s, pos);
  }
  return idx == 7 && DoorPolicyManager::ValidateSchedule(out);
}

bool ToUtcTm(int64_t epoch_sec, struct tm& out_tm) {
  std::time_t t = static_cast<std::time_t>(epoch_sec);
#if defined(_WIN32)
  return gmtime_s(&out_tm, &t) == 0;
#else
  return gmtime_r(&t, &out_tm) != nullptr;
#endif
}

}  // namespace

DoorPolicyManager::DoorPolicyManager() {
  SetDefaultPolicy(policy_);
}

void DoorPolicyManager::SetDefaultPolicy(AtomDoorPolicy& out) {
  out = AtomDoorPolicy{};
  out.relay_gpio         = kDefaultRelayGpio;
  out.relay_active_level = kDefaultRelayActiveLevel;
  out.relay_pulse_ms     = kDefaultRelayPulseMs;
  out.auto_unlock        = true;
  out.any_face_unlock    = true;
  out.lockdown           = false;
  out.cooldown_ms        = kDefaultFaceCooldownMs;
  out.min_conf           = kDefaultFaceMinConf;
  out.dwell_ms           = kDefaultFaceDwellMs;
  out.min_face_pct       = kDefaultMinFacePct;
  out.require_frontal    = true;
  out.tz_offset_min      = kDefaultTzOffsetMin;
  // Mon-Sat 07:00-22:00 enabled, Sun disabled by default
  for (int i = 0; i < 6; ++i) {
    out.schedule[i] = AtomDaySchedule{true, 700, 2200};
  }
  out.schedule[6] = AtomDaySchedule{false, 800, 1700};
}

uint32_t DoorPolicyManager::ClampPulseMs(uint32_t pulse_ms) {
  if (pulse_ms < kMinRelayPulseMs) return kMinRelayPulseMs;
  if (pulse_ms > kMaxRelayPulseMs) return kMaxRelayPulseMs;
  return pulse_ms;
}

bool DoorPolicyManager::IsSafeRelayGpio(int gpio_num) {
  // AtomS3R-Cam free user GPIOs: Grove Port A (1, 2) and bottom header (5, 6, 7, 8, 38, 39).
  // Reject camera pins (3,4,9,10,11,12,13,14,17,18,21,40,42,46,48), USB (19,20), Flash/PSRAM (26-37).
  switch (gpio_num) {
    case 1:
    case 2:
    case 5:
    case 6:
    case 7:
    case 8:
    case 38:
    case 39:
      return true;
    default:
      return false;
  }
}

bool DoorPolicyManager::ValidateSchedule(const AtomDaySchedule sched[7]) {
  if (!sched) return false;
  for (int i = 0; i < 7; ++i) {
    if (!IsValidHhmm(sched[i].open_hhmm) || !IsValidHhmm(sched[i].close_hhmm)) {
      return false;
    }
  }
  return true;
}

bool DoorPolicyManager::LoadFromNvs() {
  nvs_handle_t h = 0;
  esp_err_t err = nvs_open(kNvsNs, NVS_READONLY, &h);
  if (err != ESP_OK) {
    SetDefaultPolicy(policy_);
    return false;
  }
  PersistedPolicy blob{};
  size_t len = sizeof(blob);
  err = nvs_get_blob(h, kNvsKey, &blob, &len);
  nvs_close(h);

  if (err != ESP_OK || len != sizeof(blob) ||
      blob.magic != kPolicyMagic || blob.version != kPolicyVersion ||
      !ValidateSchedule(blob.policy.schedule) ||
      !IsSafeRelayGpio(blob.policy.relay_gpio)) {
    SetDefaultPolicy(policy_);
    return false;
  }

  policy_ = blob.policy;
  policy_.relay_pulse_ms = ClampPulseMs(policy_.relay_pulse_ms);
  policy_.relay_active_level = policy_.relay_active_level ? 1 : 0;
  policy_.min_conf = std::clamp(policy_.min_conf, 0.30f, 0.99f);
  if (policy_.cooldown_ms < 500) policy_.cooldown_ms = 500;
  if (policy_.cooldown_ms > 60000) policy_.cooldown_ms = 60000;
  policy_.dwell_ms = std::clamp(policy_.dwell_ms, kMinFaceDwellMs, kMaxFaceDwellMs);
  policy_.min_face_pct = std::clamp(policy_.min_face_pct, kMinFacePct, kMaxFacePct);
  return true;
}

bool DoorPolicyManager::SaveToNvs() const {
  nvs_handle_t h = 0;
  esp_err_t err = nvs_open(kNvsNs, NVS_READWRITE, &h);
  if (err != ESP_OK) return false;

  PersistedPolicy blob{};
  blob.magic   = kPolicyMagic;
  blob.version = kPolicyVersion;
  blob.policy  = policy_;

  err = nvs_set_blob(h, kNvsKey, &blob, sizeof(blob));
  if (err == ESP_OK) {
    err = nvs_commit(h);
  }
  nvs_close(h);
  return err == ESP_OK;
}

bool DoorPolicyManager::Set(const AtomDoorPolicy& next) {
  if (!IsSafeRelayGpio(next.relay_gpio) || !ValidateSchedule(next.schedule)) {
    return false;
  }
  policy_ = next;
  policy_.relay_pulse_ms = ClampPulseMs(policy_.relay_pulse_ms);
  policy_.relay_active_level = policy_.relay_active_level ? 1 : 0;
  policy_.min_conf = std::clamp(policy_.min_conf, 0.30f, 0.99f);
  if (policy_.cooldown_ms < 500) policy_.cooldown_ms = 500;
  if (policy_.cooldown_ms > 60000) policy_.cooldown_ms = 60000;
  policy_.dwell_ms = std::clamp(policy_.dwell_ms, kMinFaceDwellMs, kMaxFaceDwellMs);
  policy_.min_face_pct = std::clamp(policy_.min_face_pct, kMinFacePct, kMaxFacePct);
  if (policy_.tz_offset_min < -720 || policy_.tz_offset_min > 840) {
    policy_.tz_offset_min = kDefaultTzOffsetMin;
  }
  SaveToNvs();
  return true;
}

bool DoorPolicyManager::ApplyPolicyJson(const std::string& json_line, std::string& out_err) {
  out_err.clear();
  AtomDoorPolicy next = policy_;

  size_t pos = json_line.find('{');
  if (pos == std::string::npos) {
    out_err = "invalid_json";
    return false;
  }
  ++pos;
  SkipWs(json_line, pos);
  if (pos < json_line.size() && json_line[pos] == '}') {
    return true;
  }

  while (pos < json_line.size()) {
    std::string key;
    if (!ParseJsonStr(json_line, pos, key)) {
      out_err = "invalid_json";
      return false;
    }
    SkipWs(json_line, pos);
    if (pos >= json_line.size() || json_line[pos] != ':') {
      out_err = "invalid_json";
      return false;
    }
    ++pos;
    SkipWs(json_line, pos);

    if (key == "lockdown") {
      if (!ParseBool(json_line, pos, next.lockdown)) { out_err = "invalid_lockdown"; return false; }
    } else if (key == "auto_unlock") {
      if (!ParseBool(json_line, pos, next.auto_unlock)) { out_err = "invalid_auto_unlock"; return false; }
    } else if (key == "any_face_unlock") {
      if (!ParseBool(json_line, pos, next.any_face_unlock)) { out_err = "invalid_any_face_unlock"; return false; }
    } else if (key == "pulse_ms") {
      double v = 0;
      if (!ParseNumber(json_line, pos, v) || v < 0) { out_err = "invalid_pulse_ms"; return false; }
      next.relay_pulse_ms = ClampPulseMs(static_cast<uint32_t>(std::lround(v)));
    } else if (key == "relay_gpio") {
      double v = 0;
      if (!ParseNumber(json_line, pos, v)) { out_err = "invalid_relay_gpio"; return false; }
      int g = static_cast<int>(std::lround(v));
      if (!IsSafeRelayGpio(g)) { out_err = "unsafe_relay_gpio"; return false; }
      next.relay_gpio = g;
    } else if (key == "relay_active") {
      double v = 0;
      if (!ParseNumber(json_line, pos, v)) { out_err = "invalid_relay_active"; return false; }
      next.relay_active_level = (std::lround(v) != 0) ? 1 : 0;
    } else if (key == "cooldown_ms") {
      double v = 0;
      if (!ParseNumber(json_line, pos, v) || v < 0) { out_err = "invalid_cooldown"; return false; }
      next.cooldown_ms = static_cast<uint32_t>(std::clamp(std::lround(v), 500L, 60000L));
    } else if (key == "min_conf") {
      double v = 0;
      if (!ParseNumber(json_line, pos, v)) { out_err = "invalid_min_conf"; return false; }
      next.min_conf = std::clamp(static_cast<float>(v), 0.30f, 0.99f);
    } else if (key == "dwell_ms") {
      double v = 0;
      if (!ParseNumber(json_line, pos, v) || v < 0) { out_err = "invalid_dwell_ms"; return false; }
      next.dwell_ms = std::clamp(static_cast<uint32_t>(std::lround(v)), kMinFaceDwellMs, kMaxFaceDwellMs);
    } else if (key == "min_face_pct") {
      double v = 0;
      if (!ParseNumber(json_line, pos, v) || v < 0) { out_err = "invalid_min_face_pct"; return false; }
      next.min_face_pct = static_cast<uint8_t>(std::clamp(std::lround(v), static_cast<long>(kMinFacePct), static_cast<long>(kMaxFacePct)));
    } else if (key == "require_frontal") {
      if (!ParseBool(json_line, pos, next.require_frontal)) { out_err = "invalid_require_frontal"; return false; }
    } else if (key == "tz_min") {
      double v = 0;
      if (!ParseNumber(json_line, pos, v)) { out_err = "invalid_tz_min"; return false; }
      int tz = static_cast<int>(std::lround(v));
      if (tz < -720 || tz > 840) { out_err = "invalid_tz_min"; return false; }
      next.tz_offset_min = static_cast<int16_t>(tz);
    } else if (key == "schedule") {
      AtomDaySchedule parsed[7];
      if (!ParseScheduleArray(json_line, pos, parsed)) {
        out_err = "invalid_schedule";
        return false;
      }
      for (int i = 0; i < 7; ++i) next.schedule[i] = parsed[i];
    } else {
      if (!SkipAnyValue(json_line, pos)) {
        out_err = "invalid_json";
        return false;
      }
    }

    SkipWs(json_line, pos);
    if (pos >= json_line.size()) {
      out_err = "invalid_json";
      return false;
    }
    if (json_line[pos] == '}') {
      ++pos;
      break;
    }
    if (json_line[pos] != ',') {
      out_err = "invalid_json";
      return false;
    }
    ++pos;
    SkipWs(json_line, pos);
  }

  return Set(next);
}

std::string DoorPolicyManager::FormatLocalIso(int64_t utc_epoch_sec, int16_t tz_offset_min) {
  if (utc_epoch_sec <= 0) {
    return "1970-01-01T00:00:00";
  }
  const int64_t local_sec = utc_epoch_sec + static_cast<int64_t>(tz_offset_min) * 60LL;
  struct tm t{};
  if (!ToUtcTm(local_sec, t)) {
    return "1970-01-01T00:00:00";
  }
  char buf[80];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
                t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
                t.tm_hour, t.tm_min, t.tm_sec);
  return std::string(buf);
}

bool DoorPolicyManager::EvaluateSchedule(int64_t utc_epoch_sec,
                                         bool time_synced,
                                         AtomDaySchedule* out_today,
                                         std::string* out_iso,
                                         const char** out_reason) const {
  if (out_iso) {
    *out_iso = time_synced ? FormatLocalIso(utc_epoch_sec, policy_.tz_offset_min)
                           : "1970-01-01T00:00:00";
  }
  if (out_today) {
    *out_today = AtomDaySchedule{false, 0, 0};
  }
  if (policy_.lockdown) {
    if (out_reason) *out_reason = "lockdown";
    return false;
  }
  if (!time_synced || utc_epoch_sec < 1700000000LL) {
    if (out_reason) *out_reason = "clock_unsynced";
    return false;
  }

  const int64_t local_sec = utc_epoch_sec + static_cast<int64_t>(policy_.tz_offset_min) * 60LL;
  struct tm t{};
  if (!ToUtcTm(local_sec, t)) {
    if (out_reason) *out_reason = "clock_unsynced";
    return false;
  }

  const int idx = (t.tm_wday + 6) % 7;  // Mon=0 .. Sun=6
  const AtomDaySchedule& today = policy_.schedule[idx];
  if (out_today) {
    *out_today = today;
  }
  if (!today.enabled || today.open_hhmm == today.close_hhmm) {
    if (out_reason) *out_reason = "outside_schedule";
    return false;
  }

  const uint16_t now_hhmm = static_cast<uint16_t>(t.tm_hour * 100 + t.tm_min);
  bool ok = false;
  if (today.open_hhmm < today.close_hhmm) {
    ok = (now_hhmm >= today.open_hhmm) && (now_hhmm < today.close_hhmm);
  } else {
    ok = (now_hhmm >= today.open_hhmm) || (now_hhmm < today.close_hhmm);
  }
  if (out_reason) {
    *out_reason = ok ? "ok" : "outside_schedule";
  }
  return ok;
}

}  // namespace atoms3r
