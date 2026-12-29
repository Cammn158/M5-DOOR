#include "cam_pins.h"
#include "door_policy.h"
#include "door_relay.h"
#include "echo_audio.h"
#include "face_intent_gate.h"
#include "face_store.h"
#include "grove_uart_proto.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <sys/time.h>
#include <vector>

#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "img_converters.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

// Detect available esp-dl face detection & recognition headers (v3 vs v2)
#if __has_include("human_face_detect.hpp") && __has_include("human_face_recognition.hpp")
#define ATOMS3R_HAS_ESPDL_V3 1
#include "human_face_detect.hpp"
#include "human_face_recognition.hpp"
#if __has_include("human_face_feat.hpp")
#include "human_face_feat.hpp"
#endif
#elif __has_include("human_face_detect_msr01.hpp") && __has_include("human_face_detect_mnp01.hpp") && \
    __has_include("face_recognition_112_v1_s8.hpp")
#define ATOMS3R_HAS_ESPDL_V2 1
#include "human_face_detect_msr01.hpp"
#include "human_face_detect_mnp01.hpp"
#include "face_recognition_112_v1_s8.hpp"
#endif

namespace atoms3r {
namespace {

constexpr const char* kTag = "atoms3r_cam";
constexpr int64_t kEnrollTimeoutUs    = 15LL * 1000LL * 1000LL;  // 15s enroll capture window
constexpr int64_t kEnrollSampleGapUs  = 150LL * 1000LL;          // 150ms between averaged samples
constexpr size_t  kEnrollSamples      = 5;                       // Average 5 frames for stability
constexpr int64_t kDwellEmbedGapUs    = 350LL * 1000LL;          // Sample face embedding every 350ms during steady hold
constexpr size_t  kDwellMaxSamples    = 3;                       // Average up to 3 steady frames before matching
constexpr int64_t kPreviewTimeoutUs   = 60LL * 1000LL * 1000LL;  // 60s safety timeout for manual preview
constexpr int64_t kPreviewFastUs      = 65LL * 1000LL;           // ~15 fps over USB-C CDC
constexpr uint8_t kPreviewJpgQuality  = 30;
constexpr int     kDefaultCamRotDeg   = 90;                      // 90° CW default (GC0308 mounted sideways)
constexpr const char* kCamCfgNvsNs    = "cam_cfg";
constexpr const char* kCamCfgRotKey   = "rot_deg";

// Thread-safe USB-C Serial/JTAG CDC transport to the Intel NUC hub.
// Frees Grove Port A (GPIO 2 Yellow / GPIO 1 White) completely for the door relay.
class UsbCdcTransport {
 public:
  bool Init() {
    tx_mutex_ = xSemaphoreCreateMutex();
    if (!tx_mutex_) return false;

    usb_serial_jtag_driver_config_t cfg{};
    cfg.rx_buffer_size = 4096;
    cfg.tx_buffer_size = 8192;
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
      return false;
    }
    // Silence ESP_LOG on the USB console so JSON-lines & binary JPEG frames stay clean.
    esp_log_level_set("*", ESP_LOG_NONE);
    return true;
  }

  void SendLine(const std::string& line) {
    if (!tx_mutex_ || line.empty() || !usb_serial_jtag_is_connected()) return;
    if (xSemaphoreTake(tx_mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
      WriteAllLocked(reinterpret_cast<const uint8_t*>(line.data()), line.size());
      xSemaphoreGive(tx_mutex_);
    }
  }

  void SendBytes(const uint8_t* data, size_t len, TickType_t wait_ticks = pdMS_TO_TICKS(100)) {
    if (!tx_mutex_ || !data || len == 0 || !usb_serial_jtag_is_connected()) return;
    if (xSemaphoreTake(tx_mutex_, wait_ticks) == pdTRUE) {
      WriteAllLocked(data, len);
      xSemaphoreGive(tx_mutex_);
    }
  }

  int ReadBytes(uint8_t* buf, size_t max_len, TickType_t ticks_to_wait) {
    return usb_serial_jtag_read_bytes(buf, max_len, ticks_to_wait);
  }

 private:
  void WriteAllLocked(const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len && usb_serial_jtag_is_connected()) {
      const size_t chunk = std::min<size_t>(256, len - sent);
      const int n = usb_serial_jtag_write_bytes(data + sent, chunk, pdMS_TO_TICKS(30));
      if (n <= 0) break;
      sent += static_cast<size_t>(n);
    }
  }

  SemaphoreHandle_t tx_mutex_ = nullptr;
};

struct PreviewState {
  std::mutex mutex;
  bool       manual_on = false;
  int64_t    deadline_us = 0;
};

struct FaceBoxNorm {
  bool    valid = false;
  uint8_t x0 = 0;
  uint8_t y0 = 0;
  uint8_t x1 = 0;
  uint8_t y1 = 0;
};

inline uint8_t NormCoord(int v, int dim) {
  if (dim <= 0) return 0;
  const int c = std::clamp(v, 0, dim);
  return static_cast<uint8_t>((c * 255) / dim);
}

int LoadCamRotationDeg() {
  nvs_handle_t h = 0;
  if (nvs_open(kCamCfgNvsNs, NVS_READONLY, &h) != ESP_OK) return kDefaultCamRotDeg;
  int32_t deg = kDefaultCamRotDeg;
  if (nvs_get_i32(h, kCamCfgRotKey, &deg) != ESP_OK) {
    deg = kDefaultCamRotDeg;
  }
  nvs_close(h);
  if (deg != 0 && deg != 90 && deg != 180 && deg != 270) return kDefaultCamRotDeg;
  return static_cast<int>(deg);
}

void SaveCamRotationDeg(int deg) {
  nvs_handle_t h = 0;
  if (nvs_open(kCamCfgNvsNs, NVS_READWRITE, &h) != ESP_OK) return;
  nvs_set_i32(h, kCamCfgRotKey, static_cast<int32_t>(deg));
  nvs_commit(h);
  nvs_close(h);
}

// Rotates RGB565 frame clockwise by 0/90/180/270 deg into out_buf (caller allocates W*H*2).
void RotateRgb565(const uint8_t* src_bytes,
                  uint16_t src_w,
                  uint16_t src_h,
                  int deg,
                  uint16_t* out_buf,
                  uint16_t& out_w,
                  uint16_t& out_h) {
  const auto* src = reinterpret_cast<const uint16_t*>(src_bytes);
  if (deg == 90) {
    out_w = src_h;
    out_h = src_w;
    for (uint16_t y = 0; y < src_h; ++y) {
      const uint16_t dx = static_cast<uint16_t>(src_h - 1 - y);
      const uint16_t* srow = src + static_cast<size_t>(y) * src_w;
      for (uint16_t x = 0; x < src_w; ++x) {
        out_buf[static_cast<size_t>(x) * out_w + dx] = srow[x];
      }
    }
  } else if (deg == 180) {
    out_w = src_w;
    out_h = src_h;
    const size_t total = static_cast<size_t>(src_w) * src_h;
    for (size_t i = 0; i < total; ++i) {
      out_buf[total - 1 - i] = src[i];
    }
  } else if (deg == 270) {
    out_w = src_h;
    out_h = src_w;
    for (uint16_t y = 0; y < src_h; ++y) {
      const uint16_t* srow = src + static_cast<size_t>(y) * src_w;
      for (uint16_t x = 0; x < src_w; ++x) {
        const uint16_t dy = static_cast<uint16_t>(src_w - 1 - x);
        out_buf[static_cast<size_t>(dy) * out_w + y] = srow[x];
      }
    }
  } else {
    out_w = src_w;
    out_h = src_h;
    std::memcpy(out_buf, src, static_cast<size_t>(src_w) * src_h * sizeof(uint16_t));
  }
}

void SendPreviewFrame(const uint8_t* img_bytes,
                      uint16_t img_w,
                      uint16_t img_h,
                      const FaceBoxNorm& box,
                      UsbCdcTransport& link) {
  if (!img_bytes || img_w < 2 || img_h < 2) return;
  const uint16_t pw = static_cast<uint16_t>(img_w / 2);
  const uint16_t ph = static_cast<uint16_t>(img_h / 2);
  const size_t px_count = static_cast<size_t>(pw) * ph;
  constexpr size_t kHalfBufPixels = 160 * 120;  // Fits both 160x120 and 120x160
  if (px_count > kHalfBufPixels) return;
  static uint16_t* s_half_buf = nullptr;
  if (!s_half_buf) {
    s_half_buf = static_cast<uint16_t*>(
        heap_caps_malloc(kHalfBufPixels * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_half_buf) {
      s_half_buf = static_cast<uint16_t*>(malloc(kHalfBufPixels * sizeof(uint16_t)));
    }
    if (!s_half_buf) return;
  }

  const auto* src = reinterpret_cast<const uint16_t*>(img_bytes);
  for (uint16_t y = 0; y < ph; ++y) {
    const uint16_t* row = src + (static_cast<size_t>(y) * 2) * img_w;
    uint16_t* dst = s_half_buf + static_cast<size_t>(y) * pw;
    for (uint16_t x = 0; x < pw; ++x) {
      dst[x] = row[static_cast<size_t>(x) * 2];
    }
  }

  uint8_t* jpg = nullptr;
  size_t jpg_len = 0;
  if (!fmt2jpg(reinterpret_cast<uint8_t*>(s_half_buf),
               px_count * sizeof(uint16_t),
               pw,
               ph,
               PIXFORMAT_RGB565,
               kPreviewJpgQuality,
               &jpg,
               &jpg_len)) {
    return;
  }

  std::vector<uint8_t> frame;
  const bool ok = GroveUartProto::BuildPreviewFrame(
      jpg, jpg_len, pw, ph,
      box.valid, box.x0, box.y0, box.x1, box.y1, frame);
  free(jpg);
  if (ok) {
    link.SendBytes(frame.data(), frame.size());
  }
}

struct EnrollState {
  std::mutex         mutex;
  bool               active = false;
  bool               saw_face = false;
  std::string        name;
  int64_t            deadline_us = 0;
  int64_t            last_sample_us = 0;
  size_t             sample_count = 0;
  std::vector<float> sum_embed;
};

// Wrapper around esp-dl face detection + embedding extraction
class FacePipeline {
 public:
  bool Init() {
#if defined(ATOMS3R_HAS_ESPDL_V3)
    detector_ = std::make_unique<HumanFaceDetect>();
    // Moderate thresholds for GC0308 indoor recall; FaceIntentGate enforces higher score + pose/dwell
    detector_->set_score_thr(0.35f, 0);
    detector_->set_score_thr(0.40f, 1);
    feat_extractor_ = std::make_unique<HumanFaceFeat>();
    ESP_LOGI(kTag, "Initialized esp-dl v3 HumanFaceDetect (thr=0.35/0.40) + HumanFaceFeat");
    return true;
#elif defined(ATOMS3R_HAS_ESPDL_V2)
    msr01_ = std::make_unique<HumanFaceDetectMSR01>(0.3F, 0.3F, 10, 0.3F);
    mnp01_ = std::make_unique<HumanFaceDetectMNP01>(0.4F, 0.3F, 10);
    recognizer_ = std::make_unique<FaceRecognition112V1S8>();
    ESP_LOGI(kTag, "Initialized esp-dl v2 MSR01/MNP01 + FaceRecognition112V1S8");
    return true;
#else
    ESP_LOGW(kTag, "esp-dl face headers not found; running camera/UART pipeline without model inference");
    return false;
#endif
  }

  // Fast detector-only pass: returns best face bbox, detector score, and 5 keypoints.
  bool DetectBestFace(uint8_t* buf,
                      uint16_t width,
                      uint16_t height,
                      FaceObservation& out_obs,
                      FaceBoxNorm* out_box = nullptr) {
    out_obs = FaceObservation{};
    if (out_box) *out_box = FaceBoxNorm{};
    if (!buf || width == 0 || height == 0) return false;

#if defined(ATOMS3R_HAS_ESPDL_V3)
    if (!detector_) return false;
    dl::image::img_t img{};
    img.data = buf;
    img.width = width;
    img.height = height;
    img.pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565BE;

    auto& results = detector_->run(img);
    if (results.empty()) return false;

    const dl::detect::result_t* best = nullptr;
    int best_area = -1;
    for (const auto& res : results) {
      if (res.box.size() < 4 || res.keypoint.size() < 10) continue;
      const int w = std::max(0, res.box[2] - res.box[0]);
      const int h = std::max(0, res.box[3] - res.box[1]);
      const int area = w * h;
      if (area > best_area) {
        best_area = area;
        best = &res;
      }
    }
    if (!best) return false;

    out_obs.valid = true;
    out_obs.score = best->score;
    out_obs.img_w = static_cast<int>(width);
    out_obs.img_h = static_cast<int>(height);
    out_obs.x0 = best->box[0];
    out_obs.y0 = best->box[1];
    out_obs.x1 = best->box[2];
    out_obs.y1 = best->box[3];
    out_obs.has_keypoints = true;
    for (size_t i = 0; i < 10; ++i) {
      out_obs.kp[i] = best->keypoint[i];
    }

    if (out_box) {
      out_box->valid = true;
      out_box->x0 = NormCoord(best->box[0], static_cast<int>(width));
      out_box->y0 = NormCoord(best->box[1], static_cast<int>(height));
      out_box->x1 = NormCoord(best->box[2], static_cast<int>(width));
      out_box->y1 = NormCoord(best->box[3], static_cast<int>(height));
    }
    return true;
#else
    (void)buf;
    (void)width;
    (void)height;
    return false;
#endif
  }

  // Runs face recognition embedding model on a previously detected face's keypoints.
  bool ExtractEmbedding(uint8_t* buf,
                        uint16_t width,
                        uint16_t height,
                        const FaceObservation& obs,
                        std::vector<float>& out_embedding) {
    out_embedding.clear();
    if (!buf || width == 0 || height == 0 || !obs.valid || !obs.has_keypoints) return false;

#if defined(ATOMS3R_HAS_ESPDL_V3)
    if (!feat_extractor_) return false;
    dl::image::img_t img{};
    img.data = buf;
    img.width = width;
    img.height = height;
    img.pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565BE;

    std::vector<int> kp(obs.kp, obs.kp + 10);
    dl::TensorBase* feat_tensor = feat_extractor_->run(img, kp);
    if (!feat_tensor || !feat_tensor->data || feat_tensor->size <= 0) return false;
    const size_t dim = std::min<size_t>(static_cast<size_t>(feat_tensor->size), kFaceMaxEmbedDim);
    out_embedding.resize(dim);
    const float scale = std::ldexp(1.0f, feat_tensor->exponent);
    if (feat_tensor->dtype == dl::DATA_TYPE_FLOAT) {
      const auto* ptr = static_cast<const float*>(feat_tensor->data);
      for (size_t i = 0; i < dim; ++i) {
        out_embedding[i] = ptr[i];
      }
    } else if (feat_tensor->dtype == dl::DATA_TYPE_INT8) {
      const auto* ptr = static_cast<const int8_t*>(feat_tensor->data);
      for (size_t i = 0; i < dim; ++i) {
        out_embedding[i] = static_cast<float>(ptr[i]) * scale;
      }
    } else if (feat_tensor->dtype == dl::DATA_TYPE_INT16) {
      const auto* ptr = static_cast<const int16_t*>(feat_tensor->data);
      for (size_t i = 0; i < dim; ++i) {
        out_embedding[i] = static_cast<float>(ptr[i]) * scale;
      }
    } else {
      return false;
    }
    return true;
#else
    (void)obs;
    return false;
#endif
  }

 private:
#if defined(ATOMS3R_HAS_ESPDL_V3)
  std::unique_ptr<HumanFaceDetect> detector_;
  std::unique_ptr<HumanFaceFeat> feat_extractor_;
#elif defined(ATOMS3R_HAS_ESPDL_V2)
  std::unique_ptr<HumanFaceDetectMSR01> msr01_;
  std::unique_ptr<HumanFaceDetectMNP01> mnp01_;
  std::unique_ptr<FaceRecognition112V1S8> recognizer_;
#endif
};

bool PowerOnAndInitCamera(esp_err_t* out_err = nullptr) {
  if (out_err) *out_err = ESP_OK;
  // Mandatory AtomS3R-Cam power-on sequence (SPEC §2.3):
  // Drive CAM_PWDN (GPIO 18) Active LOW and delay >= 500ms before esp_camera_init()
  gpio_config_t pwdn_cfg{};
  pwdn_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(kCamPinPwdn));
  pwdn_cfg.mode = GPIO_MODE_OUTPUT;
  pwdn_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
  pwdn_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
  pwdn_cfg.intr_type = GPIO_INTR_DISABLE;

  esp_err_t err = gpio_config(&pwdn_cfg);
  if (err != ESP_OK) {
    if (out_err) *out_err = err;
    ESP_LOGE(kTag, "Failed to configure CAM_PWDN GPIO %d: %s",
             static_cast<int>(kCamPinPwdn), esp_err_to_name(err));
    return false;
  }
  gpio_set_level(kCamPinPwdn, kCamPwdnActiveLevel);
  ESP_LOGI(kTag, "CAM_PWDN (GPIO %d) driven LOW; waiting %lu ms...",
           static_cast<int>(kCamPinPwdn), static_cast<unsigned long>(kCamPwdnDelayMs));
  vTaskDelay(pdMS_TO_TICKS(kCamPwdnDelayMs));

  camera_config_t config{};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0       = static_cast<int>(kCamPinD0);
  config.pin_d1       = static_cast<int>(kCamPinD1);
  config.pin_d2       = static_cast<int>(kCamPinD2);
  config.pin_d3       = static_cast<int>(kCamPinD3);
  config.pin_d4       = static_cast<int>(kCamPinD4);
  config.pin_d5       = static_cast<int>(kCamPinD5);
  config.pin_d6       = static_cast<int>(kCamPinD6);
  config.pin_d7       = static_cast<int>(kCamPinD7);
  config.pin_xclk     = static_cast<int>(kCamPinXclk);
  config.pin_pclk     = static_cast<int>(kCamPinPclk);
  config.pin_vsync    = static_cast<int>(kCamPinVsync);
  config.pin_href     = static_cast<int>(kCamPinHref);
  config.pin_sccb_sda = static_cast<int>(kCamPinSiod);
  config.pin_sccb_scl = static_cast<int>(kCamPinSioc);
  config.pin_pwdn     = -1;  // Already powered ON above; prevent esp_camera from toggling polarity
  config.pin_reset    = kCamPinReset;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_RGB565;
  config.frame_size   = FRAMESIZE_QVGA;  // 320x240
  config.jpeg_quality = 12;
  config.fb_count     = esp_psram_is_initialized() ? 2 : 1;
  config.fb_location  = esp_psram_is_initialized() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  config.grab_mode    = CAMERA_GRAB_LATEST;

  err = esp_camera_init(&config);
  if (err != ESP_OK) {
    if (out_err) *out_err = err;
    ESP_LOGE(kTag, "esp_camera_init failed: %s", esp_err_to_name(err));
    return false;
  }

  sensor_t* sensor = esp_camera_sensor_get();
  if (sensor) {
    if (sensor->set_whitebal) sensor->set_whitebal(sensor, 1);
    if (sensor->set_gain_ctrl) sensor->set_gain_ctrl(sensor, 1);
    if (sensor->set_exposure_ctrl) sensor->set_exposure_ctrl(sensor, 1);
    ESP_LOGI(kTag, "Camera sensor PID=0x%04x initialized (320x240 RGB565, AWB/AGC/AEC=1)",
             static_cast<unsigned>(sensor->id.PID));
  }
  return true;
}

struct AppContext {
  UsbCdcTransport    link;
  FaceStore          store;
  DoorPolicyManager  policy;
  DoorRelay          relay;
  EchoAudio          audio;
  std::mutex         policy_mutex;
  EnrollState        enroll;
  PreviewState       preview;
  FacePipeline       pipeline;
  GroveUartProto*    proto = nullptr;
  std::atomic<int>   rot_deg{kDefaultCamRotDeg};
  std::atomic<bool>  time_synced{false};
  int64_t            last_face_unlock_us = 0;
  int64_t            last_face_denied_us = 0;
  bool               cam_ok = false;
  bool               pipeline_ok = false;
  esp_err_t          cam_err = ESP_OK;
};

int64_t CurrentUtcEpochSec() {
  struct timeval tv{};
  gettimeofday(&tv, nullptr);
  return static_cast<int64_t>(tv.tv_sec);
}

std::string FormatStatusEvent(AppContext& ctx) {
  AtomDoorPolicy pol{};
  {
    std::lock_guard<std::mutex> lock(ctx.policy_mutex);
    pol = ctx.policy.Get();
  }
  const int64_t epoch = CurrentUtcEpochSec();
  const bool synced = ctx.time_synced.load();
  AtomDaySchedule today{};
  std::string iso;
  const char* reason = "ok";
  bool allowed = false;
  {
    std::lock_guard<std::mutex> lock(ctx.policy_mutex);
    allowed = ctx.policy.EvaluateSchedule(epoch, synced, &today, &iso, &reason);
  }

  const unsigned iram_kb =
      static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024u);
  const unsigned min_iram_kb =
      static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024u);
  const unsigned psram_kb =
      static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) / 1024u);

  char buf[768];
  std::snprintf(
      buf, sizeof(buf),
      "{\"evt\":\"status\",\"fw\":\"%s\",\"faces\":%u,\"cam_ok\":%s,\"cam_err\":\"%s\","
      "\"audio_ok\":%s,\"mic_on\":%s,\"vol\":%d,"
      "\"iram_kb\":%u,\"min_iram_kb\":%u,\"psram_kb\":%u,"
      "\"relay_gpio\":%d,\"relay_active\":%u,\"pulse_ms\":%lu,\"relay_on\":%s,"
      "\"auto_unlock\":%s,\"any_face_unlock\":%s,\"lockdown\":%s,\"cooldown_ms\":%lu,\"min_conf\":%.2f,"
      "\"dwell_ms\":%lu,\"min_face_pct\":%u,\"require_frontal\":%s,"
      "\"tz_min\":%d,\"time_synced\":%s,\"allowed_now\":%s,\"reason\":\"%s\","
      "\"rtc_iso\":\"%s\",\"rot_deg\":%d}\n",
      kFirmwareVersion,
      static_cast<unsigned>(ctx.store.Count()),
      ctx.cam_ok ? "true" : "false",
      esp_err_to_name(ctx.cam_err),
      ctx.audio.IsAvailable() ? "true" : "false",
      ctx.audio.IsMicStreaming() ? "true" : "false",
      ctx.audio.GetVolume(),
      iram_kb,
      min_iram_kb,
      psram_kb,
      ctx.relay.GpioNum(),
      static_cast<unsigned>(ctx.relay.ActiveLevel()),
      static_cast<unsigned long>(pol.relay_pulse_ms),
      ctx.relay.IsActive() ? "true" : "false",
      pol.auto_unlock ? "true" : "false",
      pol.any_face_unlock ? "true" : "false",
      pol.lockdown ? "true" : "false",
      static_cast<unsigned long>(pol.cooldown_ms),
      static_cast<double>(pol.min_conf),
      static_cast<unsigned long>(pol.dwell_ms),
      static_cast<unsigned>(pol.min_face_pct),
      pol.require_frontal ? "true" : "false",
      static_cast<int>(pol.tz_offset_min),
      synced ? "true" : "false",
      allowed ? "true" : "false",
      reason ? reason : "ok",
      iso.c_str(),
      ctx.rot_deg.load());
  return std::string(buf);
}

void UsbRxTask(void* arg) {
  auto* ctx = static_cast<AppContext*>(arg);
  uint8_t rx_chunk[512];
  // Demultiplex binary speaker frames (\xAA\x55AU + u16 len + PCM16 + u16 fletcher16)
  // and normal JSON-lines commands cleanly without colliding.
  enum class RxState { Text, Magic1, Magic2, Magic3, LenLo, LenHi, Payload, CkLo, CkHi };
  RxState st = RxState::Text;
  uint16_t payload_len = 0;
  uint16_t payload_pos = 0;
  uint8_t ck_lo = 0;
  static uint8_t aud_buf[kAudioMaxFrameBytes + 4];
  uint8_t text_batch[256];
  size_t text_len = 0;

  auto flush_text = [&]() {
    if (text_len > 0 && ctx->proto) {
      ctx->proto->FeedBytes(text_batch, text_len);
      text_len = 0;
    }
  };
  auto push_text = [&](uint8_t b) {
    text_batch[text_len++] = b;
    if (text_len >= sizeof(text_batch) || b == '\n') flush_text();
  };

  while (true) {
    const int n = ctx->link.ReadBytes(rx_chunk, sizeof(rx_chunk), pdMS_TO_TICKS(20));
    if (n <= 0) {
      flush_text();
      continue;
    }
    for (int i = 0; i < n; ++i) {
      const uint8_t b = rx_chunk[i];
      switch (st) {
        case RxState::Text:
          if (b == kAudioSpkMagic[0]) { flush_text(); st = RxState::Magic1; }
          else push_text(b);
          break;
        case RxState::Magic1:
          if (b == kAudioSpkMagic[1]) st = RxState::Magic2;
          else { push_text(kAudioSpkMagic[0]); push_text(b); st = RxState::Text; }
          break;
        case RxState::Magic2:
          if (b == kAudioSpkMagic[2]) st = RxState::Magic3;
          else { push_text(b); st = RxState::Text; }
          break;
        case RxState::Magic3:
          if (b == kAudioSpkMagic[3]) st = RxState::LenLo;
          else { push_text(b); st = RxState::Text; }
          break;
        case RxState::LenLo:
          aud_buf[0] = b;
          payload_len = b;
          st = RxState::LenHi;
          break;
        case RxState::LenHi:
          aud_buf[1] = b;
          payload_len = static_cast<uint16_t>(payload_len | (static_cast<uint16_t>(b) << 8));
          if (payload_len == 0 || payload_len > kAudioMaxFrameBytes || (payload_len & 1u) != 0) {
            st = RxState::Text;
          } else {
            payload_pos = 0;
            st = RxState::Payload;
          }
          break;
        case RxState::Payload:
          aud_buf[2 + payload_pos++] = b;
          if (payload_pos >= payload_len) st = RxState::CkLo;
          break;
        case RxState::CkLo:
          ck_lo = b;
          st = RxState::CkHi;
          break;
        case RxState::CkHi: {
          const uint16_t rx_ck = static_cast<uint16_t>(ck_lo | (static_cast<uint16_t>(b) << 8));
          const uint16_t calc = GroveUartProto::Fletcher16(aud_buf, 2 + payload_len);
          if (rx_ck == calc) {
            ctx->audio.FeedSpeakerPcm(reinterpret_cast<const int16_t*>(aud_buf + 2), payload_len / 2);
          }
          st = RxState::Text;
          break;
        }
      }
    }
    flush_text();
  }
}

}  // namespace
}  // namespace atoms3r

extern "C" void app_main(void) {
  using namespace atoms3r;

  // 1. Initialize NVS flash for persistent face embeddings & door policy
  esp_err_t nvs_err = nvs_flash_init();
  if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    nvs_err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(nvs_err);

  static AppContext ctx;

  // 2. Load DoorPolicy from NVS and initialize Relay SAFE-OFF FIRST (no boot glitch)
  ctx.policy.LoadFromNvs();
  {
    const AtomDoorPolicy pol = ctx.policy.Get();
    ctx.relay.Init(pol.relay_gpio, pol.relay_active_level);
  }

  // 3. Initialize USB-C Serial/JTAG CDC transport to NUC
  ctx.link.Init();

  // 4. Load enrolled faces & camera rotation
  ctx.store.Init();
  ctx.rot_deg.store(LoadCamRotationDeg());

  GroveUartProto proto(
      ctx.store,
      [&](const std::string& line) { ctx.link.SendLine(line); },
      [&](const std::string& name) {
        std::lock_guard<std::mutex> lock(ctx.enroll.mutex);
        if (!ctx.cam_ok || !ctx.pipeline_ok) {
          ctx.link.SendLine(GroveUartProto::FormatEnrolledErr("no_face"));
          return;
        }
        if (ctx.enroll.active) {
          ctx.link.SendLine(GroveUartProto::FormatErr("enroll_busy"));
          return;
        }
        ctx.enroll.active = true;
        ctx.enroll.saw_face = false;
        ctx.enroll.name = name;
        ctx.enroll.deadline_us = esp_timer_get_time() + kEnrollTimeoutUs;
        ctx.enroll.last_sample_us = 0;
        ctx.enroll.sample_count = 0;
        ctx.enroll.sum_embed.clear();
      },
      kFirmwareVersion,
      [](int /*rate*/) { /* USB-C CDC runs at native USB speed */ },
      [&](bool on) {
        std::lock_guard<std::mutex> lock(ctx.preview.mutex);
        ctx.preview.manual_on = on;
        ctx.preview.deadline_us = on ? (esp_timer_get_time() + kPreviewTimeoutUs) : 0;
      },
      [&](int deg) {
        ctx.rot_deg.store(deg);
        SaveCamRotationDeg(deg);
      });

  proto.SetDoorHandlers(
      // unlock command from NUC (Funnel web or M5 desk controller)
      [&](int req_pulse_ms, const std::string& src, const std::string& actor) {
        uint32_t pulse_ms = kDefaultRelayPulseMs;
        {
          std::lock_guard<std::mutex> lock(ctx.policy_mutex);
          pulse_ms = (req_pulse_ms > 0)
                         ? DoorPolicyManager::ClampPulseMs(static_cast<uint32_t>(req_pulse_ms))
                         : ctx.policy.Get().relay_pulse_ms;
        }
        if (ctx.relay.Pulse(pulse_ms) == ESP_OK) {
          ctx.audio.PlayChime(AtomChime::UnlockOk);
          ctx.link.SendLine(GroveUartProto::FormatDoorUnlock(
              src.c_str(), actor.c_str(), 0, 0.0f, pulse_ms));
        } else {
          ctx.link.SendLine(GroveUartProto::FormatErr("relay_failed"));
        }
      },
      // lock command (immediately force relay OFF)
      [&]() { ctx.relay.ForceOff(); },
      // sync_time command from NUC
      [&](int64_t epoch_sec, bool has_tz, int tz_min) {
        struct timeval tv{};
        tv.tv_sec = static_cast<time_t>(epoch_sec);
        tv.tv_usec = 0;
        settimeofday(&tv, nullptr);
        ctx.time_synced.store(true);
        int16_t tz_eff = kDefaultTzOffsetMin;
        {
          std::lock_guard<std::mutex> lock(ctx.policy_mutex);
          AtomDoorPolicy pol = ctx.policy.Get();
          if (has_tz && tz_min >= -720 && tz_min <= 840 && pol.tz_offset_min != tz_min) {
            pol.tz_offset_min = static_cast<int16_t>(tz_min);
            ctx.policy.Set(pol);
          }
          tz_eff = ctx.policy.Get().tz_offset_min;
        }
        const std::string iso = DoorPolicyManager::FormatLocalIso(epoch_sec, tz_eff);
        ctx.link.SendLine(GroveUartProto::FormatTimeSynced(epoch_sec, iso.c_str()));
      },
      // set_policy command from NUC
      [&](const std::string& raw_json) {
        std::string err;
        bool ok = false;
        AtomDoorPolicy next_pol{};
        {
          std::lock_guard<std::mutex> lock(ctx.policy_mutex);
          ok = ctx.policy.ApplyPolicyJson(raw_json, err);
          next_pol = ctx.policy.Get();
        }
        if (ok) {
          if (next_pol.relay_gpio != ctx.relay.GpioNum() ||
              next_pol.relay_active_level != ctx.relay.ActiveLevel()) {
            ctx.relay.Reconfigure(next_pol.relay_gpio, next_pol.relay_active_level);
          }
          ctx.link.SendLine(GroveUartProto::FormatPolicyApplied(true));
        } else {
          ctx.link.SendLine(GroveUartProto::FormatPolicyApplied(false, err.c_str()));
        }
      },
      // status command from NUC
      [&]() { ctx.link.SendLine(FormatStatusEvent(ctx)); });

  proto.SetAudioHandlers(
      [&](const std::string& kind) { ctx.audio.PlayChimeByName(kind); },
      [&](int vol) {
        ctx.audio.SetVolume(vol);
        ctx.link.SendLine(GroveUartProto::FormatAudioState(
            ctx.audio.IsAvailable(), ctx.audio.IsMicStreaming(), ctx.audio.GetVolume()));
      },
      [&](bool on, const std::string& mode) {
        ctx.audio.SetMicStreaming(on, mode);
        if (on) ctx.audio.PlayChime(AtomChime::ListenBeep);
        ctx.link.SendLine(GroveUartProto::FormatAudioState(
            ctx.audio.IsAvailable(), ctx.audio.IsMicStreaming(), ctx.audio.GetVolume()));
      },
      [&]() { ctx.audio.FlushSpeaker(); });

  ctx.proto = &proto;

  jpgSetRgb565BE(true);

  // 5. Power on GC0308 (GPIO 18 LOW >= 500ms) and initialize camera (I2C_NUM_0) + esp-dl FIRST
  //    so camera GDMA acquires contiguous Internal DMA SRAM before EchoAudio I2S/tasks start.
  ctx.cam_ok = PowerOnAndInitCamera(&ctx.cam_err);
  if (ctx.cam_ok) {
    ctx.pipeline_ok = ctx.pipeline.Init();
  } else {
    ctx.link.SendLine(GroveUartProto::FormatErr("camera_init_failed"));
  }

  // 5b. Auto-detect & initialize Atomic Echo Base (I2C_NUM_1 GPIO 38/39 + I2S0 GPIO 5/6/7/8)
  ctx.audio.Init(
      [&](const int16_t* pcm, size_t samples) {
        static std::vector<uint8_t> mic_frame;
        if (mic_frame.capacity() < 1300) mic_frame.reserve(1300);
        if (GroveUartProto::BuildMicAudioFrame(pcm, samples, mic_frame)) {
          // Bounded wait so mic streaming never starves JSON control events (pong/unlock/status)
          ctx.link.SendBytes(mic_frame.data(), mic_frame.size(), pdMS_TO_TICKS(15));
        }
      },
      [&](int rms) {
        ctx.link.SendLine(GroveUartProto::FormatVoiceTrigger(rms));
      });

  // 6. Start USB-C CDC RX command handler task on Core 1 (6KB stack in Internal RAM for NVS ops)
  xTaskCreatePinnedToCore(UsbRxTask, "usb_cdc_rx", 6144, &ctx, 5, nullptr, 1);

  // 7. Announce readiness over USB-C
  proto.SendReady();

  // 5. Main camera capture, rotation, preview streaming, enrollment, and anti-passerby face recognition loop
  int64_t last_preview_us = 0;
  std::vector<float> embedding;
  FaceIntentGate face_gate;
  std::vector<float> dwell_embed_sum;
  size_t dwell_embed_count = 0;
  int64_t last_dwell_embed_us = 0;
  constexpr size_t kRotBufPixels = 320u * 240u;
  auto* rot_buf = static_cast<uint16_t*>(
      heap_caps_malloc(kRotBufPixels * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!rot_buf) {
    rot_buf = static_cast<uint16_t*>(malloc(kRotBufPixels * sizeof(uint16_t)));
  }
  if (!rot_buf) {
    ESP_LOGE(kTag, "Failed to allocate RGB565 rotation buffer");
  }

  auto finalize_enrollment = [&](const std::string& ename,
                                 const std::vector<float>& sum_embed,
                                 size_t count) {
    if (count == 0 || sum_embed.empty()) {
      ctx.link.SendLine(GroveUartProto::FormatEnrolledErr("no_face"));
      return;
    }
    std::vector<float> avg(sum_embed.size());
    const float inv = 1.0f / static_cast<float>(count);
    for (size_t i = 0; i < sum_embed.size(); ++i) {
      avg[i] = sum_embed[i] * inv;
    }
    std::vector<float> norm(sum_embed.size());
    const float* final_ptr = FaceStore::NormalizeEmbedding(
                                 avg.data(), static_cast<uint16_t>(avg.size()), norm.data())
                                 ? norm.data()
                                 : avg.data();
    int new_id = 0;
    const EnrollStatus st = ctx.store.Enroll(
        ename.c_str(), final_ptr, static_cast<uint16_t>(avg.size()), &new_id);
    if (st == EnrollStatus::Ok) {
      ctx.link.SendLine(GroveUartProto::FormatEnrolledOk(new_id, ename.c_str()));
    } else if (st == EnrollStatus::Full) {
      ctx.link.SendLine(GroveUartProto::FormatEnrolledErr("full"));
    } else {
      ctx.link.SendLine(GroveUartProto::FormatEnrolledErr("store_err"));
    }
  };

  while (true) {
    if (!ctx.cam_ok) {
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    // Pause heavy esp-dl inference while active Intercom / AI Mic streaming is running
    if (ctx.audio.IsMicStreaming()) {
      vTaskDelay(pdMS_TO_TICKS(40));
      continue;
    }

    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }

    const int64_t now_us = esp_timer_get_time();

    // Check enrollment timeout first (save averaged embedding if we already got >= 1 sample)
    bool enrolling = false;
    std::string enroll_name;
    bool enroll_expired = false;
    size_t expired_samples = 0;
    std::vector<float> expired_sum;
    {
      std::lock_guard<std::mutex> lock(ctx.enroll.mutex);
      if (ctx.enroll.active) {
        if (now_us >= ctx.enroll.deadline_us) {
          enroll_expired = true;
          enroll_name = ctx.enroll.name;
          expired_samples = ctx.enroll.sample_count;
          expired_sum = std::move(ctx.enroll.sum_embed);
          ctx.enroll.active = false;
          ctx.enroll.name.clear();
          ctx.enroll.sample_count = 0;
          ctx.enroll.sum_embed.clear();
        } else {
          enrolling = true;
          enroll_name = ctx.enroll.name;
        }
      }
    }
    if (enroll_expired) {
      esp_camera_fb_return(fb);
      finalize_enrollment(enroll_name, expired_sum, expired_samples);
      continue;
    }

    bool preview_on = enrolling;
    {
      std::lock_guard<std::mutex> lock(ctx.preview.mutex);
      if (ctx.preview.manual_on) {
        if (now_us >= ctx.preview.deadline_us) {
          ctx.preview.manual_on = false;
          ctx.link.SendLine(GroveUartProto::FormatPreview(false));
        } else {
          preview_on = true;
        }
      }
    }

    const int deg = ctx.rot_deg.load();
    uint8_t* work_buf = fb->buf;
    uint16_t work_w = static_cast<uint16_t>(fb->width);
    uint16_t work_h = static_cast<uint16_t>(fb->height);
    if (deg != 0 && rot_buf && static_cast<size_t>(fb->width) * fb->height <= kRotBufPixels) {
      RotateRgb565(fb->buf, work_w, work_h, deg, rot_buf, work_w, work_h);
      work_buf = reinterpret_cast<uint8_t*>(rot_buf);
    }

    FaceBoxNorm box{};
    FaceObservation obs{};
    const bool detected = ctx.pipeline_ok
                              ? ctx.pipeline.DetectBestFace(work_buf, work_w, work_h, obs, &box)
                              : false;

    if (preview_on) {
      if (now_us - last_preview_us >= kPreviewFastUs) {
        last_preview_us = now_us;
        SendPreviewFrame(work_buf, work_w, work_h, box, ctx.link);
      }
    }

    if (enrolling) {
      face_gate.Reset();
      dwell_embed_sum.clear();
      dwell_embed_count = 0;
      last_dwell_embed_us = 0;

      const bool got_embed =
          detected && ctx.pipeline.ExtractEmbedding(work_buf, work_w, work_h, obs, embedding) &&
          !embedding.empty();
      esp_camera_fb_return(fb);

      if (got_embed) {
        bool ready_to_save = false;
        size_t cnt = 0;
        std::vector<float> sum_copy;
        {
          std::lock_guard<std::mutex> lock(ctx.enroll.mutex);
          ctx.enroll.saw_face = true;
          if (ctx.enroll.sample_count == 0 ||
              (now_us - ctx.enroll.last_sample_us) >= kEnrollSampleGapUs) {
            if (ctx.enroll.sum_embed.empty()) {
              ctx.enroll.sum_embed.assign(embedding.size(), 0.0f);
            }
            if (embedding.size() == ctx.enroll.sum_embed.size()) {
              for (size_t i = 0; i < embedding.size(); ++i) {
                ctx.enroll.sum_embed[i] += embedding[i];
              }
              ctx.enroll.sample_count++;
              ctx.enroll.last_sample_us = now_us;
              ESP_LOGI(kTag, "Enroll sample %u/%u captured",
                       static_cast<unsigned>(ctx.enroll.sample_count),
                       static_cast<unsigned>(kEnrollSamples));
            }
            if (ctx.enroll.sample_count >= kEnrollSamples) {
              ready_to_save = true;
              cnt = ctx.enroll.sample_count;
              sum_copy = std::move(ctx.enroll.sum_embed);
              ctx.enroll.active = false;
              ctx.enroll.name.clear();
              ctx.enroll.sample_count = 0;
              ctx.enroll.sum_embed.clear();
            }
          }
        }
        if (ready_to_save) {
          finalize_enrollment(enroll_name, sum_copy, cnt);
        }
      } else {
        vTaskDelay(pdMS_TO_TICKS(preview_on ? 15 : 50));
      }
      continue;
    }

    // Normal recognition mode with multi-layer anti-passerby gate:
    // requires close, centered, frontal, stationary face held continuously for pol.dwell_ms.
    AtomDoorPolicy pol{};
    {
      std::lock_guard<std::mutex> lock(ctx.policy_mutex);
      pol = ctx.policy.Get();
    }

    FaceGateConfig gate_cfg{};
    gate_cfg.dwell_ms        = pol.dwell_ms;
    gate_cfg.min_face_pct    = pol.min_face_pct;
    gate_cfg.require_frontal = pol.require_frontal;

    const FaceGateResult gate_res = face_gate.Update(obs, now_us, gate_cfg);
    if (gate_res.anchor_reset || gate_res.status == FaceGateStatus::Idle) {
      dwell_embed_sum.clear();
      dwell_embed_count = 0;
      last_dwell_embed_us = 0;
    }

    // Accumulate up to kDwellMaxSamples embeddings while face stays stationary,
    // improving recognition accuracy without slowing down detection FPS on non-qualifying frames.
    const bool want_sample =
        detected &&
        ((gate_res.status == FaceGateStatus::Holding &&
          gate_res.elapsed_ms >= 250 &&
          dwell_embed_count < kDwellMaxSamples &&
          (dwell_embed_count == 0 || (now_us - last_dwell_embed_us) >= kDwellEmbedGapUs)) ||
         (gate_res.status == FaceGateStatus::Ready && dwell_embed_count == 0));

    if (want_sample) {
      if (ctx.pipeline.ExtractEmbedding(work_buf, work_w, work_h, obs, embedding) &&
          !embedding.empty()) {
        if (dwell_embed_sum.empty()) {
          dwell_embed_sum.assign(embedding.size(), 0.0f);
        }
        if (embedding.size() == dwell_embed_sum.size()) {
          for (size_t i = 0; i < embedding.size(); ++i) {
            dwell_embed_sum[i] += embedding[i];
          }
          dwell_embed_count++;
          last_dwell_embed_us = now_us;
        }
      }
    }

    esp_camera_fb_return(fb);

    if (gate_res.status == FaceGateStatus::Ready) {
      // Reset gate immediately so the next trigger requires a fresh steady dwell
      face_gate.Reset();

      FaceMatchResult match{};
      if (dwell_embed_count > 0 && !dwell_embed_sum.empty()) {
        const float inv = 1.0f / static_cast<float>(dwell_embed_count);
        std::vector<float> avg(dwell_embed_sum.size());
        for (size_t i = 0; i < dwell_embed_sum.size(); ++i) {
          avg[i] = dwell_embed_sum[i] * inv;
        }
        std::vector<float> norm(avg.size());
        const float* query_ptr = FaceStore::NormalizeEmbedding(
                                     avg.data(), static_cast<uint16_t>(avg.size()), norm.data())
                                     ? norm.data()
                                     : avg.data();
        match = ctx.store.Match(query_ptr, static_cast<uint16_t>(avg.size()), pol.min_conf);
      }
      dwell_embed_sum.clear();
      dwell_embed_count = 0;
      last_dwell_embed_us = 0;

      if (match.matched) {
        ctx.link.SendLine(GroveUartProto::FormatMatch(match.id, match.name, match.conf));

        if (pol.auto_unlock) {
          const int64_t cooldown_us = static_cast<int64_t>(pol.cooldown_ms) * 1000LL;
          const char* reason = "ok";
          bool allowed = false;
          {
            std::lock_guard<std::mutex> lock(ctx.policy_mutex);
            allowed = ctx.policy.EvaluateSchedule(
                CurrentUtcEpochSec(), ctx.time_synced.load(), nullptr, nullptr, &reason);
          }
          if (allowed) {
            if (ctx.last_face_unlock_us == 0 || (now_us - ctx.last_face_unlock_us) >= cooldown_us) {
              ctx.last_face_unlock_us = now_us;
              if (ctx.relay.Pulse(pol.relay_pulse_ms) == ESP_OK) {
                ctx.audio.PlayChime(AtomChime::UnlockOk);
                ctx.link.SendLine(GroveUartProto::FormatDoorUnlock(
                    "face", match.name, match.id, match.conf, pol.relay_pulse_ms));
              }
            }
          } else {
            if (ctx.last_face_denied_us == 0 || (now_us - ctx.last_face_denied_us) >= cooldown_us) {
              ctx.last_face_denied_us = now_us;
              ctx.audio.PlayChime(AtomChime::AccessDenied);
              ctx.link.SendLine(GroveUartProto::FormatDoorDenied(
                  "face", match.name, match.id, match.conf, reason));
            }
          }
        }
      } else {
        if (pol.auto_unlock && pol.any_face_unlock) {
          const char* reason = "ok";
          bool allowed = false;
          {
            std::lock_guard<std::mutex> lock(ctx.policy_mutex);
            allowed = ctx.policy.EvaluateSchedule(
                CurrentUtcEpochSec(), ctx.time_synced.load(), nullptr, nullptr, &reason);
          }
          if (allowed) {
            const int64_t cooldown_us = static_cast<int64_t>(pol.cooldown_ms) * 1000LL;
            if (ctx.last_face_unlock_us == 0 ||
                (now_us - ctx.last_face_unlock_us) >= cooldown_us) {
              ctx.last_face_unlock_us = now_us;
              if (ctx.relay.Pulse(pol.relay_pulse_ms) == ESP_OK) {
                ctx.audio.PlayChime(AtomChime::UnlockOk);
                ctx.link.SendLine(GroveUartProto::FormatDoorUnlock(
                    "face_any", "Khach", -1, match.conf, pol.relay_pulse_ms));
              }
            }
          } else {
            ctx.link.SendLine(GroveUartProto::FormatUnknown(match.conf));
          }
        } else {
          ctx.link.SendLine(GroveUartProto::FormatUnknown(match.conf));
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(preview_on ? 15 : 30));
  }
}
