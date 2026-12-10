#include "live/LiveAdaptation.h"

#include "live/types/LiveHealth.h"

#include <algorithm>
#include "live/types/Names.h"

namespace pp::live {

int64_t LiveAdaptation::AudioBpsForPressure(double path_pressure, int64_t comfort_bps) {
  const int64_t comfort = std::clamp(comfort_bps, kMinAudioBps, kDefaultAudioBps);
  const double p = std::clamp(path_pressure, 0.0, 1.0);
  if (p <= 0.15) {
    return comfort;
  }
  // Linear toward kMinAudioBps as pressure → 1.
  const double t = (p - 0.15) / 0.85;
  const double bps = static_cast<double>(comfort) * (1.0 - t) + static_cast<double>(kMinAudioBps) * t;
  return std::max(kMinAudioBps, static_cast<int64_t>(bps));
}

LiveAdaptationDecision LiveAdaptation::Evaluate(const LiveAdaptationInput& in) {
  LiveAdaptationDecision out;
  out.publish_audio = !in.muted;
  out.target_audio_bps = AudioBpsForPressure(in.path_pressure, kComfortAudioBps);
  out.reason = "audio_priority";

  int64_t budget = in.per_user_up_bps;
  if (budget <= 0) {
    budget = kDefaultAudioBps + kDefaultVideoLoBps; // unbounded → treat as comfortable
  }

  // Cap audio by remaining uplink when budget is tight.
  if (out.publish_audio && budget < out.target_audio_bps) {
    out.target_audio_bps = std::max(kMinAudioBps, budget);
    out.reason = "uplink_cap_audio";
  }

  const bool path_ok = in.path_pressure < kLivePressurePoor;
  int64_t remaining = budget;
  if (out.publish_audio) {
    remaining -= out.target_audio_bps;
  }

  const bool want_video = in.camera_user_wants && path_ok && remaining >= kMinVideoLoBps;
  if (want_video) {
    out.publish_video_lo = true;
    out.target_video_lo_bps = std::min(kDefaultVideoLoBps, remaining);
    if (out.target_video_lo_bps < kMinVideoLoBps) {
      out.publish_video_lo = false;
      out.target_video_lo_bps = 0;
      out.reason = "uplink_too_low_for_video";
    } else {
      remaining -= out.target_video_lo_bps;
      out.reason = "audio_plus_video_lo";
    }
  } else if (in.camera_user_wants && !path_ok) {
    out.reason = "path_pressure_drop_video";
    out.pressure_dropped_video = true;
  } else if (in.camera_user_wants) {
    out.reason = "uplink_too_low_for_video";
  }

  if (in.allow_video_hi && out.publish_video_lo && path_ok && remaining >= kDefaultVideoHiBps / 2) {
    out.publish_video_hi = true;
    out.target_video_hi_bps = std::min(kDefaultVideoHiBps, remaining);
    out.reason = "audio_plus_lo_hi";
  }

  out.video_fits = out.publish_video_lo || out.publish_video_hi;
  return out;
}

LiveAdaptationDecision LiveAdaptationSteadier::Step(const LiveAdaptationDecision& next, const int64_t now_ms) {
  if (next.pressure_dropped_video) {
    held_for_pressure_ = true;
    clear_since_ms_ = 0;
    return next;
  }
  if (!held_for_pressure_) {
    return next;
  }
  if (!next.video_fits) {
    held_for_pressure_ = false; // off for another reason (the camera, the budget): that one is judged afresh
    clear_since_ms_ = 0;
    return next;
  }
  if (clear_since_ms_ == 0) {
    clear_since_ms_ = now_ms;
  }
  if (now_ms - clear_since_ms_ >= kSteadyMs) {
    held_for_pressure_ = false;
    clear_since_ms_ = 0;
    return next;
  }
  LiveAdaptationDecision held = next;
  held.publish_video_lo = false;
  held.publish_video_hi = false;
  held.target_video_lo_bps = 0;
  held.target_video_hi_bps = 0;
  held.video_fits = false;
  held.reason = "path_pressure_settling";
  return held;
}

MediaTargets LiveAdaptation::ToMediaTargets(const LiveAdaptationDecision& decision) {
  MediaTargets targets;
  targets.send_video = decision.video_fits;
  targets.audio_bps = decision.target_audio_bps;
  targets.video_bps = decision.target_video_lo_bps;
  return targets;
}

double LiveAdaptation::PressureFromPath(const int64_t queue_delay_ms, const uint32_t loss_permille) {
  const double from_delay = queue_delay_ms > 0 ? static_cast<double>(queue_delay_ms) / 125.0 : 0.0;
  const double from_loss = static_cast<double>(loss_permille) / 100.0;
  return std::clamp(std::max(from_delay, from_loss), 0.0, 1.0);
}

int64_t LiveAdaptation::UpBpsWithin(const int64_t quoted_up_bps, const uint64_t path_bytes_per_s) {
  if (path_bytes_per_s == 0) {
    return quoted_up_bps;
  }
  const auto path_bps = static_cast<int64_t>(path_bytes_per_s * 8);
  return quoted_up_bps <= 0 ? path_bps : std::min(quoted_up_bps, path_bps);
}

bool LiveAdaptation::CameraPathAllowsVideo(const double path_pressure, const int64_t per_user_up_bps) {
  LiveAdaptationInput in;
  in.camera_user_wants = true;
  in.path_pressure = path_pressure;
  in.per_user_up_bps = per_user_up_bps;
  return Evaluate(in).video_fits;
}

const char* LiveAdaptation::ChannelTypeName(LiveMediaRole role) {
  switch (role) {
    case LiveMediaRole::Audio:
      return "reliable_ordered";
    case LiveMediaRole::VideoLo:
    case LiveMediaRole::VideoHi:
      return "latest_lossy";
  }
  return "best_effort";
}

bool LiveTopology::ShouldUseMediaRelay(size_t joined_count) {
  return joined_count >= 3;
}

bool LiveTopology::ShouldSoftMigrateToRelay(size_t previous_joined, size_t new_joined) {
  return previous_joined < 3 && new_joined >= 3;
}

LivePathAction LiveTopology::DecidePath(size_t joined_count, bool has_relay_hint) {
  if (joined_count >= 3) {
    return LivePathAction::UseRelay;
  }
  if (has_relay_hint) {
    return LivePathAction::IgnoreRelayHint;
  }
  return LivePathAction::StayP2p;
}

int64_t LiveAdaptation::QuoteWantUpBps(const bool video_allowed) {
  return kDefaultAudioBps + (video_allowed ? kDefaultVideoLoBps : 0);
}

} // namespace pp::live
