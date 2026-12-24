#include "grove_uart_proto.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace atoms3r {

namespace {

void SkipWs(const std::string& s, size_t& pos) {
  while (pos < s.size() &&
         (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
    ++pos;
  }
}

bool HexVal(char c, uint32_t& out) {
  if (c >= '0' && c <= '9') {
    out = static_cast<uint32_t>(c - '0');
    return true;
  }
  if (c >= 'a' && c <= 'f') {
    out = static_cast<uint32_t>(c - 'a' + 10);
    return true;
  }
  if (c >= 'A' && c <= 'F') {
    out = static_cast<uint32_t>(c - 'A' + 10);
    return true;
  }
  return false;
}

bool ParseHex4(const std::string& s, size_t& pos, uint32_t& out) {
  if (pos + 4 > s.size()) return false;
  uint32_t val = 0;
  for (int i = 0; i < 4; ++i) {
    uint32_t d = 0;
    if (!HexVal(s[pos + i], d)) return false;
    val = (val << 4) | d;
  }
  pos += 4;
  out = val;
  return true;
}

void AppendUtf8(std::string& out, uint32_t cp) {
  if (cp <= 0x7Fu) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFu) {
    out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0xFFFFu) {
    out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0x10FFFFu) {
    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

bool ParseJsonString(const std::string& s, size_t& pos, std::string& out) {
  out.clear();
  if (pos >= s.size() || s[pos] != '"') return false;
  ++pos;

  while (pos < s.size()) {
    const unsigned char ch = static_cast<unsigned char>(s[pos++]);
    if (ch == '"') {
      return true;
    }
    if (ch < 0x20u) {
      return false;  // Unescaped control character
    }
    if (ch != '\\') {
      out.push_back(static_cast<char>(ch));
      continue;
    }
    if (pos >= s.size()) return false;
    const char esc = s[pos++];
    switch (esc) {
      case '"':  out.push_back('"');  break;
      case '\\': out.push_back('\\'); break;
      case '/':  out.push_back('/');  break;
      case 'b':  out.push_back('\b'); break;
      case 'f':  out.push_back('\f'); break;
      case 'n':  out.push_back('\n'); break;
      case 'r':  out.push_back('\r'); break;
      case 't':  out.push_back('\t'); break;
      case 'u': {
        uint32_t cp = 0;
        if (!ParseHex4(s, pos, cp)) return false;
        if (cp >= 0xD800u && cp <= 0xDBFFu) {
          // UTF-16 surrogate pair
          if (pos + 2 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
            pos += 2;
            uint32_t low = 0;
            if (!ParseHex4(s, pos, low) || low < 0xDC00u || low > 0xDFFFu) return false;
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
          } else {
            return false;
          }
        }
        AppendUtf8(out, cp);
        break;
      }
      default:
        return false;
    }
  }
  return false;
}

bool SkipJsonValue(const std::string& s, size_t& pos);

bool SkipJsonComposite(const std::string& s, size_t& pos, char open_ch, char close_ch) {
  if (pos >= s.size() || s[pos] != open_ch) return false;
  ++pos;
  SkipWs(s, pos);
  if (pos < s.size() && s[pos] == close_ch) {
    ++pos;
    return true;
  }
  while (pos < s.size()) {
    if (open_ch == '{') {
      std::string dummy_key;
      if (!ParseJsonString(s, pos, dummy_key)) return false;
      SkipWs(s, pos);
      if (pos >= s.size() || s[pos] != ':') return false;
      ++pos;
      SkipWs(s, pos);
    }
    if (!SkipJsonValue(s, pos)) return false;
    SkipWs(s, pos);
    if (pos >= s.size()) return false;
    if (s[pos] == close_ch) {
      ++pos;
      return true;
    }
    if (s[pos] != ',') return false;
    ++pos;
    SkipWs(s, pos);
  }
  return false;
}

bool SkipJsonValue(const std::string& s, size_t& pos) {
  SkipWs(s, pos);
  if (pos >= s.size()) return false;
  const char c = s[pos];
  if (c == '"') {
    std::string dummy;
    return ParseJsonString(s, pos, dummy);
  }
  if (c == '{') return SkipJsonComposite(s, pos, '{', '}');
  if (c == '[') return SkipJsonComposite(s, pos, '[', ']');
  if (s.compare(pos, 4, "true") == 0) {
    pos += 4;
    return true;
  }
  if (s.compare(pos, 5, "false") == 0) {
    pos += 5;
    return true;
  }
  if (s.compare(pos, 4, "null") == 0) {
    pos += 4;
    return true;
  }
  // Number
  const size_t start = pos;
  if (s[pos] == '-') ++pos;
  if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
  while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
  if (pos < s.size() && s[pos] == '.') {
    ++pos;
    if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
    while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
  }
  if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
    ++pos;
    if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
    if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
    while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
  }
  return pos > start;
}

bool ParseStrictInt64(const std::string& s, size_t& pos, int64_t& out_val) {
  SkipWs(s, pos);
  if (pos >= s.size()) return false;
  const size_t start = pos;
  if (s[pos] == '-') ++pos;
  if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
  while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;

  if (pos < s.size() && (s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E')) {
    return false;
  }

  const std::string num_str = s.substr(start, pos - start);
  char* end_ptr = nullptr;
  const long long parsed = std::strtoll(num_str.c_str(), &end_ptr, 10);
  if (!end_ptr || *end_ptr != '\0') return false;
  out_val = static_cast<int64_t>(parsed);
  return true;
}

bool ParseStrictInt(const std::string& s, size_t& pos, int& out_val) {
  int64_t v = 0;
  if (!ParseStrictInt64(s, pos, v)) return false;
  if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) {
    return false;
  }
  out_val = static_cast<int>(v);
  return true;
}

std::string FormatConf02(float conf) {
  if (!std::isfinite(conf)) conf = 0.0f;
  const float clamped = std::clamp(conf, 0.0f, 1.0f);
  const int scaled = static_cast<int>(std::lround(clamped * 100.0f));
  const int whole = scaled / 100;
  const int frac = scaled % 100;
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%d.%02d", whole, frac);
  return std::string(buf);
}

}  // namespace

GroveUartProto::GroveUartProto(FaceStore& store,
                               UartTxLineCallback tx_cb,
                               EnrollRequestHandler enroll_cb,
                               const char* fw_version,
                               BaudRequestHandler baud_cb,
                               PreviewRequestHandler preview_cb,
                               RotateRequestHandler rotate_cb)
    : store_(store),
      tx_cb_(std::move(tx_cb)),
      enroll_cb_(std::move(enroll_cb)),
      baud_cb_(std::move(baud_cb)),
      preview_cb_(std::move(preview_cb)),
      rotate_cb_(std::move(rotate_cb)),
      fw_version_(fw_version ? fw_version : kFirmwareVersion) {}

void GroveUartProto::SetDoorHandlers(UnlockRequestHandler unlock_cb,
                                     LockRequestHandler lock_cb,
                                     SyncTimeRequestHandler sync_time_cb,
                                     PolicyRequestHandler policy_cb,
                                     StatusRequestHandler status_cb) {
  unlock_cb_    = std::move(unlock_cb);
  lock_cb_      = std::move(lock_cb);
  sync_time_cb_ = std::move(sync_time_cb);
  policy_cb_    = std::move(policy_cb);
  status_cb_    = std::move(status_cb);
}

void GroveUartProto::SetAudioHandlers(ChimeRequestHandler chime_cb,
                                      VolumeRequestHandler vol_cb,
                                      MicRequestHandler mic_cb,
                                      AudioFlushHandler flush_cb) {
  chime_cb_ = std::move(chime_cb);
  vol_cb_   = std::move(vol_cb);
  mic_cb_   = std::move(mic_cb);
  flush_cb_ = std::move(flush_cb);
}

void GroveUartProto::Emit(const std::string& line) const {
  if (tx_cb_) {
    tx_cb_(line);
  }
}

void GroveUartProto::SendReady() const {
  Emit(FormatReady(fw_version_.c_str(), store_.Count()));
}

void GroveUartProto::FeedBytes(const uint8_t* data, size_t len) {
  if (!data || len == 0) return;

  for (size_t i = 0; i < len; ++i) {
    const char c = static_cast<char>(data[i]);
    // Drop CR and line noise (0x00 / 0xFF glitches when the Core2 resets; never valid UTF-8)
    if (c == '\r' || data[i] == 0x00u || data[i] == 0xFFu) continue;

    if (c == '\n') {
      if (rx_overflow_) {
        rx_overflow_ = false;
        rx_buf_.clear();
        Emit(FormatErr("line_too_long"));
      } else {
        if (!rx_buf_.empty()) {
          ProcessLine(rx_buf_);
          rx_buf_.clear();
        }
      }
      continue;
    }

    if (rx_overflow_) continue;

    if (rx_buf_.size() >= kMaxUartRxLine) {
      rx_overflow_ = true;
      rx_buf_.clear();
      continue;
    }
    rx_buf_.push_back(c);
  }
}

bool GroveUartProto::ParseCommandJson(const std::string& line,
                                      ParsedCommand& out_cmd,
                                      std::string& out_err) {
  out_cmd = ParsedCommand{};
  out_err.clear();

  size_t pos = 0;
  SkipWs(line, pos);
  if (pos >= line.size() || line[pos] != '{') {
    out_err = "invalid_json";
    return false;
  }
  ++pos;
  SkipWs(line, pos);

  if (pos < line.size() && line[pos] == '}') {
    out_err = "missing_cmd";
    return false;
  }

  bool has_cmd = false;
  while (pos < line.size()) {
    std::string key;
    if (!ParseJsonString(line, pos, key)) {
      out_err = "invalid_json";
      return false;
    }
    SkipWs(line, pos);
    if (pos >= line.size() || line[pos] != ':') {
      out_err = "invalid_json";
      return false;
    }
    ++pos;
    SkipWs(line, pos);

    if (key == "cmd") {
      if (!ParseJsonString(line, pos, out_cmd.cmd)) {
        out_err = "invalid_cmd";
        return false;
      }
      has_cmd = true;
    } else if (key == "name") {
      if (!ParseJsonString(line, pos, out_cmd.name)) {
        out_err = "invalid_name";
        return false;
      }
      out_cmd.has_name = true;
    } else if (key == "id") {
      if (!ParseStrictInt(line, pos, out_cmd.id)) {
        out_err = "invalid_id";
        return false;
      }
      out_cmd.has_id = true;
    } else if (key == "rate") {
      if (!ParseStrictInt(line, pos, out_cmd.rate)) {
        out_err = "invalid_rate";
        return false;
      }
      out_cmd.has_rate = true;
    } else if (key == "deg") {
      if (!ParseStrictInt(line, pos, out_cmd.deg)) {
        out_err = "invalid_deg";
        return false;
      }
      out_cmd.has_deg = true;
    } else if (key == "pulse_ms") {
      if (!ParseStrictInt(line, pos, out_cmd.pulse_ms)) {
        out_err = "invalid_pulse_ms";
        return false;
      }
      out_cmd.has_pulse_ms = true;
    } else if (key == "src") {
      if (!ParseJsonString(line, pos, out_cmd.src)) {
        out_err = "invalid_src";
        return false;
      }
      out_cmd.has_src = true;
    } else if (key == "actor") {
      if (!ParseJsonString(line, pos, out_cmd.actor)) {
        out_err = "invalid_actor";
        return false;
      }
      out_cmd.has_actor = true;
    } else if (key == "epoch") {
      if (!ParseStrictInt64(line, pos, out_cmd.epoch)) {
        out_err = "invalid_epoch";
        return false;
      }
      out_cmd.has_epoch = true;
    } else if (key == "tz_min") {
      if (!ParseStrictInt(line, pos, out_cmd.tz_min)) {
        out_err = "invalid_tz_min";
        return false;
      }
      out_cmd.has_tz_min = true;
    } else if (key == "kind") {
      if (!ParseJsonString(line, pos, out_cmd.kind)) {
        out_err = "invalid_kind";
        return false;
      }
      out_cmd.has_kind = true;
    } else if (key == "mode") {
      if (!ParseJsonString(line, pos, out_cmd.mode)) {
        out_err = "invalid_mode";
        return false;
      }
      out_cmd.has_mode = true;
    } else if (key == "v") {
      if (!ParseStrictInt(line, pos, out_cmd.vol)) {
        out_err = "invalid_v";
        return false;
      }
      out_cmd.has_vol = true;
    } else if (key == "on") {
      if (line.compare(pos, 4, "true") == 0) {
        out_cmd.on = true;
        out_cmd.has_on = true;
        pos += 4;
      } else if (line.compare(pos, 5, "false") == 0) {
        out_cmd.on = false;
        out_cmd.has_on = true;
        pos += 5;
      } else {
        out_err = "invalid_on";
        return false;
      }
    } else {
      if (!SkipJsonValue(line, pos)) {
        out_err = "invalid_json";
        return false;
      }
    }

    SkipWs(line, pos);
    if (pos >= line.size()) {
      out_err = "invalid_json";
      return false;
    }
    if (line[pos] == '}') {
      ++pos;
      break;
    }
    if (line[pos] != ',') {
      out_err = "invalid_json";
      return false;
    }
    ++pos;
    SkipWs(line, pos);
  }

  SkipWs(line, pos);
  if (pos != line.size()) {
    out_err = "invalid_json";
    return false;
  }
  if (!has_cmd || out_cmd.cmd.empty()) {
    out_err = "missing_cmd";
    return false;
  }
  return true;
}

void GroveUartProto::ProcessLine(const std::string& line) {
  // Trim trailing/leading whitespace check for empty lines
  size_t first = 0;
  SkipWs(line, first);
  if (first >= line.size()) return;

  // Skip any junk prefix before the JSON object; lines without '{' are pure noise.
  const size_t brace = line.find('{');
  if (brace == std::string::npos) return;
  const std::string json = (brace == 0) ? line : line.substr(brace);

  ParsedCommand cmd;
  std::string err;
  if (!ParseCommandJson(json, cmd, err)) {
    Emit(FormatErr(err.c_str()));
    return;
  }

  if (cmd.cmd == "ping") {
    Emit(FormatPong(fw_version_.c_str(), store_.Count()));
    return;
  }

  if (cmd.cmd == "list") {
    const std::vector<FaceSummary> items = store_.List();
    for (const auto& item : items) {
      Emit(FormatListItem(item.id, item.name));
    }
    Emit(FormatListEnd(items.size()));
    return;
  }

  if (cmd.cmd == "enroll") {
    if (!cmd.has_name || cmd.name.empty()) {
      Emit(FormatErr("missing_name"));
      return;
    }
    // Reject whitespace-only names
    bool only_ws = true;
    for (unsigned char c : cmd.name) {
      if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
        only_ws = false;
        break;
      }
    }
    if (only_ws) {
      Emit(FormatErr("missing_name"));
      return;
    }
    if (store_.Count() >= kDoorMaxFaces) {
      Emit(FormatEnrolledErr("full"));
      return;
    }
    if (!enroll_cb_) {
      Emit(FormatEnrolledErr("no_face"));
      return;
    }
    enroll_cb_(cmd.name);
    return;
  }

  if (cmd.cmd == "delete") {
    if (!cmd.has_id || cmd.id <= 0) {
      Emit(FormatErr("invalid_id"));
      return;
    }
    const bool deleted = store_.Delete(cmd.id);
    Emit(FormatDeleted(deleted, cmd.id));
    return;
  }

  if (cmd.cmd == "clear") {
    const bool cleared = store_.Clear();
    if (cleared) {
      Emit(FormatDeleted(true, 0));
    } else {
      Emit(FormatErr("clear_failed"));
    }
    return;
  }

  if (cmd.cmd == "baud") {
    if (!cmd.has_rate || (cmd.rate != 115200 && cmd.rate != kGroveUartBaudFast)) {
      Emit(FormatErr("invalid_rate"));
      return;
    }
    Emit(FormatBaud(cmd.rate));
    if (baud_cb_) {
      baud_cb_(cmd.rate);
    }
    return;
  }

  if (cmd.cmd == "preview") {
    if (!cmd.has_on) {
      Emit(FormatErr("missing_on"));
      return;
    }
    if (preview_cb_) {
      preview_cb_(cmd.on);
    }
    Emit(FormatPreview(cmd.on));
    return;
  }

  if (cmd.cmd == "rotate") {
    if (!cmd.has_deg ||
        (cmd.deg != 0 && cmd.deg != 90 && cmd.deg != 180 && cmd.deg != 270)) {
      Emit(FormatErr("invalid_deg"));
      return;
    }
    if (rotate_cb_) {
      rotate_cb_(cmd.deg);
    }
    Emit(FormatRotate(cmd.deg));
    return;
  }

  if (cmd.cmd == "unlock") {
    if (!unlock_cb_) {
      Emit(FormatErr("unlock_unsupported"));
      return;
    }
    const int pms = cmd.has_pulse_ms ? cmd.pulse_ms : 0;
    const std::string src = cmd.has_src ? cmd.src : "host";
    const std::string actor = cmd.has_actor ? cmd.actor : src;
    unlock_cb_(pms, src, actor);
    return;
  }

  if (cmd.cmd == "lock") {
    if (lock_cb_) {
      lock_cb_();
    }
    Emit(FormatDoorLocked());
    return;
  }

  if (cmd.cmd == "sync_time") {
    if (!cmd.has_epoch || cmd.epoch <= 0) {
      Emit(FormatErr("invalid_epoch"));
      return;
    }
    if (!sync_time_cb_) {
      Emit(FormatErr("sync_time_unsupported"));
      return;
    }
    sync_time_cb_(cmd.epoch, cmd.has_tz_min, cmd.tz_min);
    return;
  }

  if (cmd.cmd == "set_policy") {
    if (!policy_cb_) {
      Emit(FormatErr("policy_unsupported"));
      return;
    }
    policy_cb_(json);
    return;
  }

  if (cmd.cmd == "status") {
    if (!status_cb_) {
      Emit(FormatPong(fw_version_.c_str(), store_.Count()));
      return;
    }
    status_cb_();
    return;
  }

  if (cmd.cmd == "chime") {
    if (chime_cb_) chime_cb_(cmd.has_kind ? cmd.kind : "unlock");
    return;
  }

  if (cmd.cmd == "vol") {
    if (vol_cb_ && cmd.has_vol) vol_cb_(cmd.vol);
    return;
  }

  if (cmd.cmd == "mic") {
    if (mic_cb_ && cmd.has_on) mic_cb_(cmd.on, cmd.has_mode ? cmd.mode : "intercom");
    return;
  }

  if (cmd.cmd == "audio_flush") {
    if (flush_cb_) flush_cb_();
    return;
  }

  Emit(FormatErr("unknown_cmd"));
}

std::string GroveUartProto::EscapeJsonString(const std::string& raw) {
  std::string out;
  out.reserve(raw.size() + 8);
  for (unsigned char c : raw) {
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b";  break;
      case '\f': out += "\\f";  break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:
        if (c < 0x20u) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return out;
}

std::string GroveUartProto::FormatReady(const char* fw, size_t faces) {
  return "{\"evt\":\"ready\",\"fw\":\"" + EscapeJsonString(fw ? fw : kFirmwareVersion) +
         "\",\"faces\":" + std::to_string(faces) + "}\n";
}

std::string GroveUartProto::FormatPong(const char* fw, size_t faces) {
  return "{\"evt\":\"pong\",\"fw\":\"" + EscapeJsonString(fw ? fw : kFirmwareVersion) +
         "\",\"faces\":" + std::to_string(faces) + "}\n";
}

std::string GroveUartProto::FormatListItem(int id, const char* name) {
  return "{\"evt\":\"list_item\",\"id\":" + std::to_string(id) +
         ",\"name\":\"" + EscapeJsonString(name ? name : "") + "\"}\n";
}

std::string GroveUartProto::FormatListEnd(size_t count) {
  return "{\"evt\":\"list_end\",\"count\":" + std::to_string(count) + "}\n";
}

std::string GroveUartProto::FormatEnrolledOk(int id, const char* name) {
  return "{\"evt\":\"enrolled\",\"ok\":true,\"id\":" + std::to_string(id) +
         ",\"name\":\"" + EscapeJsonString(name ? name : "") + "\"}\n";
}

std::string GroveUartProto::FormatEnrolledErr(const char* err_reason) {
  return "{\"evt\":\"enrolled\",\"ok\":false,\"err\":\"" +
         EscapeJsonString(err_reason ? err_reason : "unknown") + "\"}\n";
}

std::string GroveUartProto::FormatDeleted(bool ok, int id) {
  return std::string("{\"evt\":\"deleted\",\"ok\":") + (ok ? "true" : "false") +
         ",\"id\":" + std::to_string(id) + "}\n";
}

std::string GroveUartProto::FormatMatch(int id, const char* name, float conf) {
  return "{\"evt\":\"match\",\"id\":" + std::to_string(id) +
         ",\"name\":\"" + EscapeJsonString(name ? name : "") +
         "\",\"conf\":" + FormatConf02(conf) + "}\n";
}

std::string GroveUartProto::FormatUnknown(float conf) {
  return "{\"evt\":\"unknown\",\"conf\":" + FormatConf02(conf) + "}\n";
}

std::string GroveUartProto::FormatErr(const char* msg) {
  return "{\"evt\":\"err\",\"msg\":\"" + EscapeJsonString(msg ? msg : "error") + "\"}\n";
}

std::string GroveUartProto::FormatBaud(int rate) {
  return "{\"evt\":\"baud\",\"rate\":" + std::to_string(rate) + "}\n";
}

std::string GroveUartProto::FormatPreview(bool enabled) {
  return std::string("{\"evt\":\"preview\",\"on\":") + (enabled ? "true" : "false") + "}\n";
}

std::string GroveUartProto::FormatRotate(int deg) {
  return "{\"evt\":\"rotate\",\"deg\":" + std::to_string(deg) + "}\n";
}

std::string GroveUartProto::FormatDoorUnlock(const char* src,
                                             const char* actor,
                                             int face_id,
                                             float conf,
                                             uint32_t pulse_ms) {
  std::string out = "{\"evt\":\"door_unlock\",\"src\":\"" +
                    EscapeJsonString(src ? src : "unknown") +
                    "\",\"actor\":\"" +
                    EscapeJsonString(actor ? actor : "") +
                    "\",\"pulse_ms\":" + std::to_string(pulse_ms);
  if (face_id > 0) {
    out += ",\"id\":" + std::to_string(face_id) + ",\"conf\":" + FormatConf02(conf);
  }
  out += "}\n";
  return out;
}

std::string GroveUartProto::FormatDoorDenied(const char* src,
                                             const char* actor,
                                             int face_id,
                                             float conf,
                                             const char* reason) {
  std::string out = "{\"evt\":\"door_denied\",\"src\":\"" +
                    EscapeJsonString(src ? src : "face") +
                    "\",\"actor\":\"" +
                    EscapeJsonString(actor ? actor : "") +
                    "\",\"reason\":\"" +
                    EscapeJsonString(reason ? reason : "denied") + "\"";
  if (face_id > 0) {
    out += ",\"id\":" + std::to_string(face_id) + ",\"conf\":" + FormatConf02(conf);
  }
  out += "}\n";
  return out;
}

std::string GroveUartProto::FormatDoorLocked() {
  return "{\"evt\":\"door_locked\"}\n";
}

std::string GroveUartProto::FormatTimeSynced(int64_t epoch, const char* iso) {
  return "{\"evt\":\"time_synced\",\"epoch\":" + std::to_string(epoch) +
         ",\"iso\":\"" + EscapeJsonString(iso ? iso : "") + "\"}\n";
}

std::string GroveUartProto::FormatPolicyApplied(bool ok, const char* err_reason) {
  std::string out = std::string("{\"evt\":\"policy\",\"ok\":") + (ok ? "true" : "false");
  if (!ok && err_reason && err_reason[0] != '\0') {
    out += ",\"err\":\"" + EscapeJsonString(err_reason) + "\"";
  }
  out += "}\n";
  return out;
}

std::string GroveUartProto::FormatVoiceTrigger(int rms) {
  return "{\"evt\":\"voice_trigger\",\"rms\":" + std::to_string(rms) + "}\n";
}

std::string GroveUartProto::FormatAudioState(bool available, bool mic_on, int vol) {
  return std::string("{\"evt\":\"audio\",\"ok\":") + (available ? "true" : "false") +
         ",\"mic\":" + (mic_on ? "true" : "false") +
         ",\"vol\":" + std::to_string(vol) + "}\n";
}

uint16_t GroveUartProto::Fletcher16(const uint8_t* data, size_t len) {
  uint16_t sum1 = 0;
  uint16_t sum2 = 0;
  for (size_t i = 0; i < len; ++i) {
    sum1 = static_cast<uint16_t>((sum1 + data[i]) % 255u);
    sum2 = static_cast<uint16_t>((sum2 + sum1) % 255u);
  }
  return static_cast<uint16_t>((sum2 << 8) | sum1);
}

bool GroveUartProto::BuildMicAudioFrame(const int16_t* pcm, size_t samples, std::vector<uint8_t>& out_frame) {
  out_frame.clear();
  const size_t payload_len = samples * sizeof(int16_t);
  if (!pcm || payload_len == 0 || payload_len > kAudioMaxFrameBytes) return false;
  out_frame.resize(6 + payload_len + 2);
  out_frame[0] = kAudioMicMagic[0];
  out_frame[1] = kAudioMicMagic[1];
  out_frame[2] = kAudioMicMagic[2];
  out_frame[3] = kAudioMicMagic[3];
  out_frame[4] = static_cast<uint8_t>(payload_len & 0xFFu);
  out_frame[5] = static_cast<uint8_t>((payload_len >> 8) & 0xFFu);
  const auto* raw = reinterpret_cast<const uint8_t*>(pcm);
  std::copy(raw, raw + payload_len, out_frame.data() + 6);
  const uint16_t cksum = Fletcher16(out_frame.data() + 4, 2 + payload_len);
  out_frame[6 + payload_len]     = static_cast<uint8_t>(cksum & 0xFFu);
  out_frame[6 + payload_len + 1] = static_cast<uint8_t>((cksum >> 8) & 0xFFu);
  return true;
}

bool GroveUartProto::BuildPreviewFrame(const uint8_t* jpg,
                                       size_t jpg_len,
                                       uint16_t width,
                                       uint16_t height,
                                       bool has_box,
                                       uint8_t bx0,
                                       uint8_t by0,
                                       uint8_t bx1,
                                       uint8_t by1,
                                       std::vector<uint8_t>& out_frame) {
  out_frame.clear();
  if (!jpg || jpg_len == 0 || jpg_len > kPreviewMaxJpegBytes) return false;
  out_frame.resize(kPreviewHeaderBytes + jpg_len + 2);
  out_frame[0] = kPreviewMagic[0];
  out_frame[1] = kPreviewMagic[1];
  out_frame[2] = kPreviewMagic[2];
  out_frame[3] = kPreviewMagic[3];
  out_frame[4] = static_cast<uint8_t>(jpg_len & 0xFFu);
  out_frame[5] = static_cast<uint8_t>((jpg_len >> 8) & 0xFFu);
  out_frame[6] = static_cast<uint8_t>(width & 0xFFu);
  out_frame[7] = static_cast<uint8_t>((width >> 8) & 0xFFu);
  out_frame[8] = static_cast<uint8_t>(height & 0xFFu);
  out_frame[9] = static_cast<uint8_t>((height >> 8) & 0xFFu);
  out_frame[10] = has_box ? 1u : 0u;
  out_frame[11] = bx0;
  out_frame[12] = by0;
  out_frame[13] = bx1;
  out_frame[14] = by1;
  std::copy(jpg, jpg + jpg_len, out_frame.data() + kPreviewHeaderBytes);
  const uint16_t cksum = Fletcher16(out_frame.data() + 4, (kPreviewHeaderBytes - 4) + jpg_len);
  out_frame[kPreviewHeaderBytes + jpg_len] = static_cast<uint8_t>(cksum & 0xFFu);
  out_frame[kPreviewHeaderBytes + jpg_len + 1] = static_cast<uint8_t>((cksum >> 8) & 0xFFu);
  return true;
}

}  // namespace atoms3r
