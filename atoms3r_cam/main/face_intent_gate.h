#pragma once

#include <cstdint>

namespace atoms3r {

// Raw face detection output from esp-dl (pixel coordinates in rotated working frame).
// Keypoint order follows esp-dl FeatImagePreprocessor::s_std_ldks_112:
//   kp[0..1] = left eye,  kp[2..3] = left mouth, kp[4..5] = nose,
//   kp[6..7] = right eye, kp[8..9] = right mouth.
struct FaceObservation {
  bool  valid         = false;
  float score         = 0.0f;
  int   img_w         = 0;
  int   img_h         = 0;
  int   x0            = 0;
  int   y0            = 0;
  int   x1            = 0;
  int   y1            = 0;
  bool  has_keypoints = false;
  int   kp[10]        = {};
};

struct FaceGateConfig {
  uint32_t dwell_ms          = 1500;   // Continuous steady hold duration before triggering unlock
  uint8_t  min_face_pct      = 25;     // Minimum face box span (% of frame width & height)
  bool     require_frontal   = true;   // Enforce 5-landmark frontal pose check (rejects side glances)
  float    min_detect_score  = 0.52f;  // Reject blurry/low-confidence motion detections
  float    roi_margin_x      = 0.18f;  // Face center X must lie within [margin, 1 - margin]
  float    roi_margin_y      = 0.12f;  // Face center Y must lie within [margin, 1 - margin]
  float    max_drift_frac    = 0.09f;  // Max center drift from dwell anchor (fraction of frame dim)
  float    max_step_frac     = 0.055f; // Max frame-to-frame center jump (fraction of frame dim)
  float    max_scale_drift   = 0.25f;  // Max relative face size change vs anchor (rejects walk-by zoom)
  uint32_t max_gap_ms        = 500;    // Brief single-frame drop tolerance (~2 frames at 4-5fps) before full reset
  float    max_yaw_ratio     = 0.28f;  // |nose_x - eye_mid_x| / eye_dist
  float    max_roll_ratio    = 0.35f;  // |dy_eye| / dx_eye
  float    min_eye_box_ratio = 0.24f;  // eye_dist / box_w
};

enum class FaceGateRejectReason : uint8_t {
  None = 0,
  NoFace,
  LowScore,
  TooSmall,
  OutOfRoi,
  NotFrontal,
  MovedTooMuch,
};

enum class FaceGateStatus : uint8_t {
  Idle = 0,     // No qualifying steady face tracked
  Holding,      // Steady frontal face inside ROI, accumulating dwell time
  Ready,        // Dwell duration + min frames + stillness satisfied -> trigger recognition/unlock
};

struct FaceGateResult {
  FaceGateStatus       status        = FaceGateStatus::Idle;
  FaceGateRejectReason reject_reason = FaceGateRejectReason::None;
  uint32_t             elapsed_ms    = 0;
  uint32_t             valid_frames  = 0;
  bool                 anchor_reset  = false;  // True when anchor was reset (e.g. passerby drifted)
};

// Multi-layer anti-passerby gate: requires a close, centered, frontal, stationary face
// held continuously for dwell_ms before permitting recognition/unlock.
class FaceIntentGate {
 public:
  FaceGateResult Update(const FaceObservation& obs, int64_t now_us, const FaceGateConfig& cfg);
  void Reset();

  bool IsHolding() const { return active_; }
  uint32_t ValidFrames() const { return valid_frames_; }

  static bool CheckFrontalPose(const FaceObservation& obs, const FaceGateConfig& cfg);
  static uint32_t ComputeMinFrames(uint32_t dwell_ms);

 private:
  void StartAnchor(float cx, float cy, float span, int64_t now_us);

  bool     active_         = false;
  int64_t  start_us_       = 0;
  int64_t  last_valid_us_  = 0;
  uint32_t valid_frames_   = 0;
  float    anchor_cx_      = 0.0f;
  float    anchor_cy_      = 0.0f;
  float    anchor_span_    = 0.0f;
  float    last_cx_        = 0.0f;
  float    last_cy_        = 0.0f;
};

}  // namespace atoms3r
