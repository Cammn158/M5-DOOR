#pragma once

#include "face_store.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace atoms3r {

constexpr const char* kFirmwareVersion       = "2.1";
constexpr size_t      kMaxUartRxLine         = 1024;
constexpr size_t      kPreviewMaxJpegBytes   = 16384;
constexpr size_t      kPreviewHeaderBytes    = 15;  // 4 magic + 2 len + 2 w + 2 h + 1 flags + 4 box
constexpr uint8_t     kPreviewMagic[4]       = {0xAA, 0x55, 0x4A, 0x50};  // "\xAA\x55JP"
constexpr uint8_t     kAudioSpkMagic[4]      = {0xAA, 0x55, 0x41, 0x55};  // "\xAA\x55AU" (NUC -> Atom)
constexpr uint8_t     kAudioMicMagic[4]      = {0xAA, 0x55, 0x4D, 0x49};  // "\xAA\x55MI" (Atom -> NUC)
constexpr size_t      kAudioMaxFrameBytes    = 2048;
constexpr int         kGroveUartBaudFast     = 921600;

// Callback invoked when a valid {"cmd":"enroll","name":"..."} command arrives
// and the store has capacity (< kDoorMaxFaces).
// Implementation may enqueue an async capture or perform synchronous capture
// and send FormatEnrolledOk / FormatEnrolledErr via tx_fn.
using EnrollRequestHandler   = std::function<void(const std::string& name)>;
using UartTxLineCallback     = std::function<void(const std::string& json_line)>;
using BaudRequestHandler     = std::function<void(int rate)>;
using PreviewRequestHandler  = std::function<void(bool enabled)>;
using RotateRequestHandler   = std::function<void(int deg)>;
using UnlockRequestHandler   = std::function<void(int pulse_ms, const std::string& src, const std::string& actor)>;
using LockRequestHandler     = std::function<void()>;
using SyncTimeRequestHandler = std::function<void(int64_t epoch_sec, bool has_tz, int tz_min)>;
using PolicyRequestHandler   = std::function<void(const std::string& raw_json)>;
using StatusRequestHandler   = std::function<void()>;
using ChimeRequestHandler    = std::function<void(const std::string& kind)>;
using VolumeRequestHandler   = std::function<void(int volume)>;
using MicRequestHandler      = std::function<void(bool on, const std::string& mode)>;
using AudioFlushHandler      = std::function<void()>;

struct ParsedCommand {
  std::string cmd;
  std::string name;
  bool        has_name = false;
  int         id = 0;
  bool        has_id = false;
  int         rate = 0;
  bool        has_rate = false;
  bool        on = false;
  bool        has_on = false;
  int         deg = 0;
  bool        has_deg = false;
  int         pulse_ms = 0;
  bool        has_pulse_ms = false;
  std::string src;
  bool        has_src = false;
  std::string actor;
  bool        has_actor = false;
  int64_t     epoch = 0;
  bool        has_epoch = false;
  int         tz_min = 0;
  bool        has_tz_min = false;
  std::string kind;
  bool        has_kind = false;
  std::string mode;
  bool        has_mode = false;
  int         vol = 0;
  bool        has_vol = false;
};

class GroveUartProto {
 public:
  GroveUartProto(FaceStore& store,
                 UartTxLineCallback tx_cb,
                 EnrollRequestHandler enroll_cb = nullptr,
                 const char* fw_version = kFirmwareVersion,
                 BaudRequestHandler baud_cb = nullptr,
                 PreviewRequestHandler preview_cb = nullptr,
                 RotateRequestHandler rotate_cb = nullptr);

  void SetDoorHandlers(UnlockRequestHandler unlock_cb,
                       LockRequestHandler lock_cb,
                       SyncTimeRequestHandler sync_time_cb,
                       PolicyRequestHandler policy_cb,
                       StatusRequestHandler status_cb);

  void SetAudioHandlers(ChimeRequestHandler chime_cb,
                        VolumeRequestHandler vol_cb,
                        MicRequestHandler mic_cb,
                        AudioFlushHandler flush_cb);

  // Feed raw UART/USB bytes; splits on '\n' (ignoring '\r') and dispatches lines.
  void FeedBytes(const uint8_t* data, size_t len);

  // Process a single complete command line (with or without trailing '\n').
  void ProcessLine(const std::string& line);

  // Sends {"evt":"ready","fw":"2.0","faces":<N>}\n via tx_cb.
  void SendReady() const;

  // Protocol JSON-line formatters (each returns string ending with '\n').
  static std::string FormatReady(const char* fw, size_t faces);
  static std::string FormatPong(const char* fw, size_t faces);
  static std::string FormatListItem(int id, const char* name);
  static std::string FormatListEnd(size_t count);
  static std::string FormatEnrolledOk(int id, const char* name);
  static std::string FormatEnrolledErr(const char* err_reason);
  static std::string FormatDeleted(bool ok, int id);
  static std::string FormatMatch(int id, const char* name, float conf);
  static std::string FormatUnknown(float conf);
  static std::string FormatErr(const char* msg);
  static std::string FormatBaud(int rate);
  static std::string FormatPreview(bool enabled);
  static std::string FormatRotate(int deg);
  static std::string FormatDoorUnlock(const char* src,
                                      const char* actor,
                                      int face_id,
                                      float conf,
                                      uint32_t pulse_ms);
  static std::string FormatDoorDenied(const char* src,
                                      const char* actor,
                                      int face_id,
                                      float conf,
                                      const char* reason);
  static std::string FormatDoorLocked();
  static std::string FormatTimeSynced(int64_t epoch, const char* iso);
  static std::string FormatPolicyApplied(bool ok, const char* err_reason = nullptr);
  static std::string FormatVoiceTrigger(int rms);
  static std::string FormatAudioState(bool available, bool mic_on, int vol);

  static uint16_t Fletcher16(const uint8_t* data, size_t len);
  static bool BuildMicAudioFrame(const int16_t* pcm, size_t samples, std::vector<uint8_t>& out_frame);
  static bool BuildPreviewFrame(const uint8_t* jpg,
                                size_t jpg_len,
                                uint16_t width,
                                uint16_t height,
                                bool has_box,
                                uint8_t bx0,
                                uint8_t by0,
                                uint8_t bx1,
                                uint8_t by1,
                                std::vector<uint8_t>& out_frame);

  static std::string EscapeJsonString(const std::string& raw);
  static bool ParseCommandJson(const std::string& line, ParsedCommand& out_cmd, std::string& out_err);

 private:
  void Emit(const std::string& line) const;

  FaceStore&             store_;
  UartTxLineCallback     tx_cb_;
  EnrollRequestHandler   enroll_cb_;
  BaudRequestHandler     baud_cb_;
  PreviewRequestHandler  preview_cb_;
  RotateRequestHandler   rotate_cb_;
  UnlockRequestHandler   unlock_cb_;
  LockRequestHandler     lock_cb_;
  SyncTimeRequestHandler sync_time_cb_;
  PolicyRequestHandler   policy_cb_;
  StatusRequestHandler   status_cb_;
  ChimeRequestHandler    chime_cb_;
  VolumeRequestHandler   vol_cb_;
  MicRequestHandler      mic_cb_;
  AudioFlushHandler      flush_cb_;
  std::string            fw_version_;
  std::string            rx_buf_;
  bool                   rx_overflow_ = false;
};

}  // namespace atoms3r
