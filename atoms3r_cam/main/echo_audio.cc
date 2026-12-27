#include "echo_audio.h"

#include "cam_pins.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "es8311_codec.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace atoms3r {
namespace {

constexpr float  kPi                 = 3.14159265358979323846f;
constexpr size_t kSpkRingCapacity    = 32768;  // 2.0s @ 16kHz in PSRAM
constexpr size_t kSpkPrebuffer       = 1600;   // 100ms smooth pre-buffer
constexpr size_t kSpkChunkSamples    = 320;    // 20ms per DMA write
constexpr size_t kMicFrameSamples    = 640;    // 40ms @ 16kHz = 1280B per USB frame
constexpr int    kVoiceTrigRmsThresh = 1400;   // Sustained voice threshold when idle
constexpr int    kVoiceTrigFrames    = 14;     // ~560ms sustained speech
constexpr int64_t kVoiceTrigCoolUs   = 6000000LL;

i2c_master_bus_handle_t        s_i2c_bus = nullptr;
i2c_master_dev_handle_t        s_pi4io_dev = nullptr;
i2s_chan_handle_t              s_tx_chan = nullptr;
i2s_chan_handle_t              s_rx_chan = nullptr;
const audio_codec_data_if_t*   s_data_if = nullptr;
const audio_codec_ctrl_if_t*   s_ctrl_if = nullptr;
const audio_codec_gpio_if_t*   s_gpio_if = nullptr;
const audio_codec_if_t*        s_codec_if = nullptr;
esp_codec_dev_handle_t         s_codec_dev = nullptr;

SemaphoreHandle_t s_ring_mtx = nullptr;
QueueHandle_t     s_chime_q = nullptr;
int16_t*          s_ring_buf = nullptr;
int16_t*          s_spk_chunk_buf = nullptr;
int16_t*          s_spk_zeros_buf = nullptr;
int16_t*          s_tone_buf = nullptr;
int16_t*          s_mic_pcm_buf = nullptr;
size_t            s_ring_rd = 0;
size_t            s_ring_wr = 0;
size_t            s_ring_cnt = 0;
bool              s_prebuf = true;

std::atomic<bool> s_available{false};
std::atomic<int>  s_volume{100};
std::atomic<bool> s_spk_busy{false};

// Custom ES8311 volume curve: pushes hardware DAC gain up to +14dB (plus ~3.6dB hw_gain offset)
// instead of esp_codec_dev's default 0dB ceiling at 100%, unlocking full output on Atomic Echo Base.
esp_codec_dev_vol_map_t s_loud_vol_map[] = {
    {0,   -95.5f},
    {20,  -30.0f},
    {40,  -16.0f},
    {60,   -6.0f},
    {80,   +4.0f},
    {90,   +9.0f},
    {100, +14.0f},
};
esp_codec_dev_vol_curve_t s_loud_vol_curve = {
    .vol_map = s_loud_vol_map,
    .count   = static_cast<int>(sizeof(s_loud_vol_map) / sizeof(s_loud_vol_map[0])),
};
std::atomic<bool> s_flush_req{false};
std::atomic<bool> s_mic_streaming{false};
std::atomic<bool> s_voice_trig_enabled{true};

MicFrameCallback     s_mic_cb;
VoiceTriggerCallback s_voice_trig_cb;

void pi4io_write_reg(uint8_t reg, uint8_t val) {
  if (!s_pi4io_dev) return;
  uint8_t buf[2] = {reg, val};
  i2c_master_transmit(s_pi4io_dev, buf, sizeof(buf), 50);
}

void enable_echo_amp(bool enable) {
  if (!s_pi4io_dev) return;
  // PI4IOE5V6408: reg 0x03 IO_DIR (bit0=output), reg 0x07 OUT_HIZ (bit0=0 drive), reg 0x05 OUT_STATE
  pi4io_write_reg(0x03, 0x01);
  pi4io_write_reg(0x07, 0x00);
  pi4io_write_reg(0x05, enable ? 0x01 : 0x00);
}

size_t ring_write_locked(const int16_t* src, size_t n) {
  const size_t avail = kSpkRingCapacity - s_ring_cnt;
  const size_t to_write = std::min(n, avail);
  if (to_write == 0) return 0;
  const size_t first = std::min(to_write, kSpkRingCapacity - s_ring_wr);
  std::memcpy(s_ring_buf + s_ring_wr, src, first * sizeof(int16_t));
  const size_t rem = to_write - first;
  if (rem > 0) std::memcpy(s_ring_buf, src + first, rem * sizeof(int16_t));
  s_ring_wr = (s_ring_wr + to_write) % kSpkRingCapacity;
  s_ring_cnt += to_write;
  return to_write;
}

size_t ring_read_locked(int16_t* dst, size_t n) {
  const size_t to_read = std::min(n, s_ring_cnt);
  if (to_read == 0) return 0;
  const size_t first = std::min(to_read, kSpkRingCapacity - s_ring_rd);
  std::memcpy(dst, s_ring_buf + s_ring_rd, first * sizeof(int16_t));
  const size_t rem = to_read - first;
  if (rem > 0) std::memcpy(dst + first, s_ring_buf, rem * sizeof(int16_t));
  s_ring_rd = (s_ring_rd + to_read) % kSpkRingCapacity;
  s_ring_cnt -= to_read;
  return to_read;
}

int compute_rms(const int16_t* buf, size_t n) {
  if (!buf || n == 0) return 0;
  uint64_t sum = 0;
  for (size_t i = 0; i < n; ++i) {
    int32_t v = buf[i];
    sum += static_cast<uint64_t>(v * v);
  }
  return static_cast<int>(std::sqrt(static_cast<double>(sum) / static_cast<double>(n)));
}

}  // namespace

bool EchoAudio::Init(MicFrameCallback mic_cb, VoiceTriggerCallback voice_trigger_cb) {
  if (s_available.load()) return true;
  s_mic_cb = std::move(mic_cb);
  s_voice_trig_cb = std::move(voice_trigger_cb);

  // 1. Initialize I2C1 (GPIO 38 SDA / GPIO 39 SCL) for Atomic Echo Base
  i2c_master_bus_config_t bus_cfg = {};
  bus_cfg.i2c_port = I2C_NUM_1;
  bus_cfg.sda_io_num = kEchoI2cSdaPin;
  bus_cfg.scl_io_num = kEchoI2cSclPin;
  bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
  bus_cfg.glitch_ignore_cnt = 7;
  bus_cfg.flags.enable_internal_pullup = true;
  if (i2c_new_master_bus(&bus_cfg, &s_i2c_bus) != ESP_OK) {
    return false;
  }

  // Probe ES8311 at 7-bit 0x18 — gracefully skip audio if Echo Base is not attached
  if (i2c_master_probe(s_i2c_bus, kEchoEs8311Addr7, 50) != ESP_OK) {
    i2c_del_master_bus(s_i2c_bus);
    s_i2c_bus = nullptr;
    s_available.store(false);
    return false;
  }

  // Optional PI4IOE5V6408 IO expander (0x43) for NS4150B Speaker Amp enable
  if (i2c_master_probe(s_i2c_bus, kEchoPi4ioAddr, 50) == ESP_OK) {
    i2c_device_config_t dev_cfg = {};
    dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev_cfg.device_address = kEchoPi4ioAddr;
    dev_cfg.scl_speed_hz = 400000;
    if (i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_pi4io_dev) == ESP_OK) {
      enable_echo_amp(true);
    }
  }

  // 2. Full-Duplex I2S0 (16kHz 16-bit mono, BCLK=8, WS=6, DOUT=5, DIN=7, no MCLK)
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num = 6;
  chan_cfg.dma_frame_num = 320;
  chan_cfg.auto_clear_after_cb = true;
  if (i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan) != ESP_OK) {
    return false;
  }

  i2s_std_config_t std_cfg = {};
  std_cfg.clk_cfg.sample_rate_hz = kEchoSampleRate;
  std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
  std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  std_cfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
  std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
  std_cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
  std_cfg.gpio_cfg.bclk = kEchoI2sBclkPin;
  std_cfg.gpio_cfg.ws   = kEchoI2sWsPin;
  std_cfg.gpio_cfg.dout = kEchoI2sDoutPin;
  std_cfg.gpio_cfg.din  = kEchoI2sDinPin;

  if (i2s_channel_init_std_mode(s_tx_chan, &std_cfg) != ESP_OK ||
      i2s_channel_init_std_mode(s_rx_chan, &std_cfg) != ESP_OK) {
    return false;
  }
  i2s_channel_enable(s_tx_chan);
  i2s_channel_enable(s_rx_chan);

  // 3. Configure ES8311 full-duplex codec via esp_codec_dev (use_mclk=false -> derives clock from BCLK)
  audio_codec_i2s_cfg_t i2s_cfg = {};
  i2s_cfg.port = I2S_NUM_0;
  i2s_cfg.tx_handle = s_tx_chan;
  i2s_cfg.rx_handle = s_rx_chan;
  s_data_if = audio_codec_new_i2s_data(&i2s_cfg);

  audio_codec_i2c_cfg_t i2c_cfg = {};
  i2c_cfg.port = I2C_NUM_1;
  i2c_cfg.addr = ES8311_CODEC_DEFAULT_ADDR;
  i2c_cfg.bus_handle = s_i2c_bus;
  s_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
  s_gpio_if = audio_codec_new_gpio();

  es8311_codec_cfg_t es_cfg = {};
  es_cfg.ctrl_if = s_ctrl_if;
  es_cfg.gpio_if = s_gpio_if;
  es_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;
  es_cfg.pa_pin = -1;
  es_cfg.use_mclk = false;  // Atomic Echo Base has no MCLK wire -> ES8311 uses BCLK internally
  es_cfg.hw_gain.pa_voltage = 5.0f;
  es_cfg.hw_gain.codec_dac_voltage = 3.3f;
  s_codec_if = es8311_codec_new(&es_cfg);

  esp_codec_dev_cfg_t dev_cfg = {};
  dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN_OUT;
  dev_cfg.codec_if = s_codec_if;
  dev_cfg.data_if = s_data_if;
  s_codec_dev = esp_codec_dev_new(&dev_cfg);

  esp_codec_dev_sample_info_t fs = {};
  fs.bits_per_sample = 16;
  fs.channel = 1;
  fs.sample_rate = kEchoSampleRate;
  if (!s_codec_dev || esp_codec_dev_open(s_codec_dev, &fs) != ESP_CODEC_DEV_OK) {
    return false;
  }
  esp_codec_dev_set_vol_curve(s_codec_dev, &s_loud_vol_curve);
  esp_codec_dev_set_out_vol(s_codec_dev, s_volume.load());
  esp_codec_dev_set_in_gain(s_codec_dev, 24.0f);

  // 4. Allocate PSRAM playback ring & task scratch buffers (off task stacks) & start tasks on Core 1
  s_ring_mtx = xSemaphoreCreateMutex();
  s_chime_q  = xQueueCreate(6, sizeof(AtomChime));
  auto alloc_pcm = [](size_t count) -> int16_t* {
    auto* p = static_cast<int16_t*>(
        heap_caps_calloc(count, sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!p) p = static_cast<int16_t*>(calloc(count, sizeof(int16_t)));
    return p;
  };
  s_ring_buf      = alloc_pcm(kSpkRingCapacity);
  s_spk_chunk_buf = alloc_pcm(kSpkChunkSamples);
  s_spk_zeros_buf = alloc_pcm(kSpkChunkSamples);
  s_tone_buf      = alloc_pcm(kSpkChunkSamples);
  s_mic_pcm_buf   = alloc_pcm(kMicFrameSamples);
  if (!s_ring_mtx || !s_chime_q || !s_ring_buf || !s_spk_chunk_buf ||
      !s_spk_zeros_buf || !s_tone_buf || !s_mic_pcm_buf) {
    return false;
  }

  s_available.store(true);
  // Pin audio tasks to Core 1 so Core 0 stays dedicated to GC0308 Camera DMA & esp-dl
  xTaskCreatePinnedToCore(PlayTaskEntry, "echo_spk", 6144, this, 5, nullptr, 1);
  xTaskCreatePinnedToCore(MicTaskEntry, "echo_mic", 6144, this, 4, nullptr, 1);
  return true;
}

bool EchoAudio::IsAvailable() const { return s_available.load(); }

void EchoAudio::SetVolume(int percent) {
  int v = std::clamp(percent, 0, 100);
  s_volume.store(v);
  if (s_available.load() && s_codec_dev) {
    esp_codec_dev_set_out_vol(s_codec_dev, v);
  }
}

int EchoAudio::GetVolume() const { return s_volume.load(); }

void EchoAudio::PlayChime(AtomChime kind) {
  if (!s_available.load() || !s_chime_q) return;
  xQueueSend(s_chime_q, &kind, 0);
}

void EchoAudio::PlayChimeByName(const std::string& kind) {
  if (kind == "unlock" || kind == "ok") PlayChime(AtomChime::UnlockOk);
  else if (kind == "denied" || kind == "err") PlayChime(AtomChime::AccessDenied);
  else if (kind == "bell" || kind == "doorbell") PlayChime(AtomChime::Doorbell);
  else if (kind == "alert" || kind == "alarm") PlayChime(AtomChime::SecurityAlert);
  else if (kind == "listen" || kind == "beep") PlayChime(AtomChime::ListenBeep);
}

void EchoAudio::FeedSpeakerPcm(const int16_t* pcm, size_t samples) {
  if (!s_available.load() || !pcm || samples == 0 || !s_ring_mtx) return;
  xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
  ring_write_locked(pcm, samples);
  xSemaphoreGive(s_ring_mtx);
}

void EchoAudio::FlushSpeaker() {
  if (!s_available.load()) return;
  s_flush_req.store(true);
  if (s_ring_mtx && xSemaphoreTake(s_ring_mtx, pdMS_TO_TICKS(30)) == pdTRUE) {
    s_ring_rd = s_ring_wr = s_ring_cnt = 0;
    s_prebuf = true;
    xSemaphoreGive(s_ring_mtx);
  }
}

bool EchoAudio::IsSpeakerBusy() const { return s_spk_busy.load(); }

void EchoAudio::SetMicStreaming(bool on, const std::string& /*mode*/) {
  if (!s_available.load()) return;
  s_mic_streaming.store(on);
}

bool EchoAudio::IsMicStreaming() const { return s_mic_streaming.load(); }

void EchoAudio::SetVoiceTriggerEnabled(bool enabled) {
  s_voice_trig_enabled.store(enabled);
}

void EchoAudio::WriteSpeakerChunk(const int16_t* pcm, size_t samples) {
  if (!s_codec_dev || samples == 0) return;
  esp_codec_dev_write(s_codec_dev, const_cast<int16_t*>(pcm), static_cast<int>(samples * sizeof(int16_t)));
}

void EchoAudio::PlayToneDirect(uint16_t freq_hz, uint32_t duration_ms, float amp) {
  if (duration_ms == 0 || !s_codec_dev || !s_tone_buf) return;
  const size_t total = (static_cast<size_t>(kEchoSampleRate) * duration_ms) / 1000u;
  if (total == 0) return;
  const size_t att = std::min<size_t>(total / 4u, 96u);
  const size_t rel = std::min<size_t>(total / 2u, 240u);
  int16_t* buf = s_tone_buf;
  float phase = 0.0f;
  const float step = (2.0f * kPi * static_cast<float>(freq_hz)) / static_cast<float>(kEchoSampleRate);
  size_t idx = 0;
  while (idx < total) {
    size_t n = std::min(kSpkChunkSamples, total - idx);
    for (size_t i = 0; i < n; ++i) {
      size_t pos = idx + i;
      float env = 1.0f;
      if (att > 0 && pos < att) env = static_cast<float>(pos) / static_cast<float>(att);
      else if (rel > 0 && pos >= total - rel) env = static_cast<float>(total - pos) / static_cast<float>(rel);
      float s = (freq_hz == 0) ? 0.0f : std::sinf(phase) * amp * env * 31000.0f;
      buf[i] = static_cast<int16_t>(std::clamp(s, -32768.0f, 32767.0f));
      phase += step;
      if (phase >= 2.0f * kPi) phase -= 2.0f * kPi;
    }
    WriteSpeakerChunk(buf, n);
    idx += n;
  }
}

void EchoAudio::ExecuteChime(AtomChime kind) {
  s_spk_busy.store(true);
  switch (kind) {
    case AtomChime::UnlockOk:
      PlayToneDirect(784, 70, 0.90f);
      PlayToneDirect(988, 70, 0.90f);
      PlayToneDirect(1318, 150, 0.95f);
      break;
    case AtomChime::AccessDenied:
      PlayToneDirect(622, 110, 0.90f);
      PlayToneDirect(0, 35, 0.0f);
      PlayToneDirect(466, 180, 0.92f);
      break;
    case AtomChime::Doorbell:
      PlayToneDirect(1318, 170, 0.95f);
      PlayToneDirect(0, 25, 0.0f);
      PlayToneDirect(1047, 280, 0.92f);
      break;
    case AtomChime::SecurityAlert:
      for (int i = 0; i < 3; ++i) {
        PlayToneDirect(1760, 95, 0.95f);
        PlayToneDirect(0, 45, 0.0f);
      }
      break;
    case AtomChime::ListenBeep:
      PlayToneDirect(988, 55, 0.85f);
      PlayToneDirect(1480, 75, 0.90f);
      break;
  }
  PlayToneDirect(0, 20, 0.0f);
  s_spk_busy.store(false);
}

void EchoAudio::PlayTaskEntry(void* arg) { static_cast<EchoAudio*>(arg)->PlayLoop(); }
void EchoAudio::MicTaskEntry(void* arg) { static_cast<EchoAudio*>(arg)->MicLoop(); }

void EchoAudio::PlayLoop() {
  int16_t* chunk = s_spk_chunk_buf;
  int16_t* zeros = s_spk_zeros_buf;
  bool streaming = false;
  int idle_ticks = 0;

  while (true) {
    if (s_flush_req.exchange(false)) {
      xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
      s_ring_rd = s_ring_wr = s_ring_cnt = 0;
      s_prebuf = true;
      xSemaphoreGive(s_ring_mtx);
      if (streaming) {
        WriteSpeakerChunk(zeros, kSpkChunkSamples);
        streaming = false;
      }
      s_spk_busy.store(false);
    }

    AtomChime chime;
    if (!streaming && xQueueReceive(s_chime_q, &chime, 0) == pdTRUE) {
      ExecuteChime(chime);
      continue;
    }

    size_t got = 0;
    xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
    if (s_prebuf && s_ring_cnt >= kSpkPrebuffer) {
      s_prebuf = false;
    }
    if (!s_prebuf && s_ring_cnt > 0) {
      got = ring_read_locked(chunk, kSpkChunkSamples);
    }
    xSemaphoreGive(s_ring_mtx);

    if (got > 0) {
      if (got < kSpkChunkSamples) {
        std::memset(chunk + got, 0, (kSpkChunkSamples - got) * sizeof(int16_t));
      }
      streaming = true;
      idle_ticks = 0;
      s_spk_busy.store(true);
      WriteSpeakerChunk(chunk, kSpkChunkSamples);
    } else if (streaming) {
      WriteSpeakerChunk(zeros, kSpkChunkSamples);
      if (++idle_ticks >= 6) {
        streaming = false;
        s_spk_busy.store(false);
        xSemaphoreTake(s_ring_mtx, portMAX_DELAY);
        if (s_ring_cnt == 0) s_prebuf = true;
        xSemaphoreGive(s_ring_mtx);
      }
    } else {
      if (xQueueReceive(s_chime_q, &chime, pdMS_TO_TICKS(15)) == pdTRUE) {
        ExecuteChime(chime);
      } else {
        vTaskDelay(pdMS_TO_TICKS(5));
      }
    }
  }
}

void EchoAudio::MicLoop() {
  int16_t* pcm = s_mic_pcm_buf;
  constexpr size_t kMicBytes = kMicFrameSamples * sizeof(int16_t);
  int speech_frames = 0;
  int64_t last_trig_us = 0;

  while (true) {
    if (!s_available.load() || !s_codec_dev || !pcm) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    if (esp_codec_dev_read(s_codec_dev, pcm, static_cast<int>(kMicBytes)) != ESP_CODEC_DEV_OK) {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }

    if (s_mic_streaming.load()) {
      speech_frames = 0;
      if (s_mic_cb) {
        s_mic_cb(pcm, kMicFrameSamples);
      }
    } else if (s_voice_trig_enabled.load() && !s_spk_busy.load()) {
      // Passive voice doorbell/receptionist trigger when visitor speaks at the door
      int rms = compute_rms(pcm, kMicFrameSamples);
      if (rms >= kVoiceTrigRmsThresh) {
        if (++speech_frames >= kVoiceTrigFrames) {
          const int64_t now_us = esp_timer_get_time();
          if (last_trig_us == 0 || (now_us - last_trig_us) >= kVoiceTrigCoolUs) {
            last_trig_us = now_us;
            if (s_voice_trig_cb) s_voice_trig_cb(rms);
          }
          speech_frames = 0;
        }
      } else {
        speech_frames = 0;
      }
    } else {
      speech_frames = 0;
    }
  }
}

}  // namespace atoms3r
