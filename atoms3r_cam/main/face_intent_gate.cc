#include "face_intent_gate.h"

#include <algorithm>
#include <cmath>

namespace atoms3r {

void FaceIntentGate::Reset() {
  active_        = false;
  start_us_      = 0;
  last_valid_us_ = 0;
  valid_frames_  = 0;
  anchor_cx_     = 0.0f;
  anchor_cy_     = 0.0f;
  anchor_span_   = 0.0f;
  last_cx_       = 0.0f;
  last_cy_       = 0.0f;
}

void FaceIntentGate::StartAnchor(float cx, float cy, float span, int64_t now_us) {
  active_        = true;
  start_us_      = now_us;
  last_valid_us_ = now_us;
  valid_frames_  = 1;
  anchor_cx_     = cx;
  anchor_cy_     = cy;
  anchor_span_   = span;
  last_cx_       = cx;
  last_cy_       = cy;
}

uint32_t FaceIntentGate::ComputeMinFrames(uint32_t dwell_ms) {
  // Expect at least ~3 fps sustained (~350ms/frame), clamped to [3, 6]
  const uint32_t est = dwell_ms / 350u;
  return std::clamp<uint32_t>(est, 3u, 6u);
}

bool FaceIntentGate::CheckFrontalPose(const FaceObservation& obs, const FaceGateConfig& cfg) {
  if (!obs.has_keypoints) return false;

  const int bw = obs.x1 - obs.x0;
  const int bh = obs.y1 - obs.y0;
  if (bw <= 0 || bh <= 0) return false;

  // esp-dl landmark order: 0=LE, 1=LM, 2=Nose, 3=RE, 4=RM
  const float le_x = static_cast<float>(obs.kp[0]);
  const float le_y = static_cast<float>(obs.kp[1]);
  const float lm_x = static_cast<float>(obs.kp[2]);
  const float lm_y = static_cast<float>(obs.kp[3]);
  const float n_x  = static_cast<float>(obs.kp[4]);
  const float n_y  = static_cast<float>(obs.kp[5]);
  const float re_x = static_cast<float>(obs.kp[6]);
  const float re_y = static_cast<float>(obs.kp[7]);
  const float rm_x = static_cast<float>(obs.kp[8]);
  const float rm_y = static_cast<float>(obs.kp[9]);

  const float dx_eye = re_x - le_x;
  const float dy_eye = re_y - le_y;
  if (dx_eye <= 2.0f) return false;  // Right eye must be to the right of left eye

  const float eye_dist = std::hypot(dx_eye, dy_eye);
  if (eye_dist < static_cast<float>(bw) * cfg.min_eye_box_ratio) {
    return false;  // Severe side-profile compresses apparent inter-ocular distance
  }

  // Reject excessive head roll (tilted sideways)
  if (std::fabs(dy_eye) / dx_eye > cfg.max_roll_ratio) {
    return false;
  }

  const float eye_mid_x   = 0.5f * (le_x + re_x);
  const float eye_mid_y   = 0.5f * (le_y + re_y);
  const float mouth_mid_x = 0.5f * (lm_x + rm_x);
  const float mouth_mid_y = 0.5f * (lm_y + rm_y);

  // Vertical anatomy check: eyes above nose, nose above mouth
  if (!(n_y > eye_mid_y + 1.0f && mouth_mid_y > n_y + 1.0f)) {
    return false;
  }

  // Horizontal yaw symmetry: nose & mouth center must stay near the eye midpoint
  const float yaw_ratio = std::fabs(n_x - eye_mid_x) / eye_dist;
  if (yaw_ratio > cfg.max_yaw_ratio) {
    return false;
  }
  const float mouth_yaw = std::fabs(mouth_mid_x - eye_mid_x) / eye_dist;
  if (mouth_yaw > cfg.max_yaw_ratio + 0.06f) {
    return false;
  }

  return true;
}

FaceGateResult FaceIntentGate::Update(const FaceObservation& obs,
                                      int64_t now_us,
                                      const FaceGateConfig& cfg) {
  FaceGateResult res{};
  const int64_t max_gap_us = static_cast<int64_t>(cfg.max_gap_ms) * 1000LL;

  auto handle_invalid_frame = [&](FaceGateRejectReason reason) -> FaceGateResult {
    res.reject_reason = reason;
    if (active_) {
      if (now_us >= last_valid_us_ && (now_us - last_valid_us_) <= max_gap_us) {
        // Tolerate brief single-frame blink/glare without resetting progress
        res.status       = FaceGateStatus::Holding;
        res.elapsed_ms   = static_cast<uint32_t>(std::max<int64_t>(0, (last_valid_us_ - start_us_) / 1000LL));
        res.valid_frames = valid_frames_;
        return res;
      }
      Reset();
      res.anchor_reset = true;
    }
    res.status = FaceGateStatus::Idle;
    return res;
  };

  if (!obs.valid || obs.img_w <= 0 || obs.img_h <= 0 ||
      obs.x1 <= obs.x0 || obs.y1 <= obs.y0) {
    return handle_invalid_frame(FaceGateRejectReason::NoFace);
  }

  if (obs.score < cfg.min_detect_score) {
    return handle_invalid_frame(FaceGateRejectReason::LowScore);
  }

  const float fw = static_cast<float>(obs.img_w);
  const float fh = static_cast<float>(obs.img_h);
  const float bw = static_cast<float>(obs.x1 - obs.x0);
  const float bh = static_cast<float>(obs.y1 - obs.y0);

  const float min_frac = static_cast<float>(std::clamp<uint8_t>(cfg.min_face_pct, 10, 80)) / 100.0f;
  const float w_frac = bw / fw;
  const float h_frac = bh / fh;
  if (w_frac < min_frac || h_frac < min_frac) {
    return handle_invalid_frame(FaceGateRejectReason::TooSmall);
  }

  const float cx = 0.5f * static_cast<float>(obs.x0 + obs.x1) / fw;
  const float cy = 0.5f * static_cast<float>(obs.y0 + obs.y1) / fh;
  if (cx < cfg.roi_margin_x || cx > (1.0f - cfg.roi_margin_x) ||
      cy < cfg.roi_margin_y || cy > (1.0f - cfg.roi_margin_y)) {
    return handle_invalid_frame(FaceGateRejectReason::OutOfRoi);
  }

  if (cfg.require_frontal && !CheckFrontalPose(obs, cfg)) {
    return handle_invalid_frame(FaceGateRejectReason::NotFrontal);
  }

  const float span = std::min(w_frac, h_frac);

  if (!active_ || now_us < last_valid_us_ || (now_us - last_valid_us_) > max_gap_us) {
    StartAnchor(cx, cy, span, now_us);
    res.status       = FaceGateStatus::Holding;
    res.elapsed_ms   = 0;
    res.valid_frames = valid_frames_;
    res.anchor_reset = true;
    return res;
  }

  // Stillness & anti-passerby checks:
  // 1) Total drift from initial anchor (catches slow walkers crossing the frame over 1-2s)
  // 2) Frame-to-frame jump (catches fast walkers or face switch)
  // 3) Relative size drift (catches people walking obliquely past the camera)
  const float drift_dist = std::hypot(cx - anchor_cx_, cy - anchor_cy_);
  const float step_dist  = std::hypot(cx - last_cx_, cy - last_cy_);
  const float scale_diff = (anchor_span_ > 1e-4f)
                               ? (std::fabs(span - anchor_span_) / anchor_span_)
                               : 0.0f;

  if (drift_dist > cfg.max_drift_frac ||
      step_dist > cfg.max_step_frac ||
      scale_diff > cfg.max_scale_drift) {
    // Re-anchor at current position and restart dwell timer from 0
    StartAnchor(cx, cy, span, now_us);
    res.status        = FaceGateStatus::Holding;
    res.reject_reason = FaceGateRejectReason::MovedTooMuch;
    res.elapsed_ms    = 0;
    res.valid_frames  = valid_frames_;
    res.anchor_reset  = true;
    return res;
  }

  last_cx_       = cx;
  last_cy_       = cy;
  last_valid_us_ = now_us;
  valid_frames_++;

  const uint32_t elapsed_ms =
      static_cast<uint32_t>(std::max<int64_t>(0, (now_us - start_us_) / 1000LL));
  const uint32_t min_frames = ComputeMinFrames(cfg.dwell_ms);

  res.elapsed_ms   = elapsed_ms;
  res.valid_frames = valid_frames_;
  if (elapsed_ms >= cfg.dwell_ms && valid_frames_ >= min_frames) {
    res.status = FaceGateStatus::Ready;
  } else {
    res.status = FaceGateStatus::Holding;
  }
  return res;
}

}  // namespace atoms3r
