#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace atoms3r {

enum class AtomChime : uint8_t {
  UnlockOk = 0,
  AccessDenied = 1,
  Doorbell = 2,
  SecurityAlert = 3,
  ListenBeep = 4,
};

using MicFrameCallback     = std::function<void(const int16_t* pcm, size_t samples)>;
using VoiceTriggerCallback = std::function<void(int rms)>;

class EchoAudio {
 public:
  bool Init(MicFrameCallback mic_cb, VoiceTriggerCallback voice_trigger_cb);
  bool IsAvailable() const;

  void SetVolume(int percent);
  int  GetVolume() const;

  void PlayChime(AtomChime kind);
  void PlayChimeByName(const std::string& kind);
  void FeedSpeakerPcm(const int16_t* pcm, size_t samples);
  void FlushSpeaker();
  bool IsSpeakerBusy() const;

  void SetMicStreaming(bool on, const std::string& mode = "intercom");
  bool IsMicStreaming() const;
  void SetVoiceTriggerEnabled(bool enabled);

 private:
  static void PlayTaskEntry(void* arg);
  static void MicTaskEntry(void* arg);
  void PlayLoop();
  void MicLoop();
  void WriteSpeakerChunk(const int16_t* pcm, size_t samples);
  void PlayToneDirect(uint16_t freq_hz, uint32_t duration_ms, float amp);
  void ExecuteChime(AtomChime kind);
};

}  // namespace atoms3r
