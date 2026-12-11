#include "live/hub/LiveNoMediaEngine.h"

#include "common/Utilities.h"

namespace pp::live {

Roe<void> LiveNoMediaEngine::StartDuplex(const std::string& session_id, MediaPacketSendFn /*send*/) {
  std::lock_guard lock(mu_);
  running_ = session_id;
  started_at_ms_ = util::MonotonicNowMs();
  return {};
}

void LiveNoMediaEngine::Stop() {
  std::lock_guard lock(mu_);
  running_.clear();
  started_at_ms_ = 0;
}

bool LiveNoMediaEngine::IsActive() const {
  std::lock_guard lock(mu_);
  return !running_.empty();
}

std::string LiveNoMediaEngine::ActiveSessionId() const {
  std::lock_guard lock(mu_);
  return running_;
}

int64_t LiveNoMediaEngine::StartedAtMs() const {
  std::lock_guard lock(mu_);
  return started_at_ms_;
}

void LiveNoMediaEngine::SetMuted(const bool muted) {
  std::lock_guard lock(mu_);
  muted_ = muted;
}

bool LiveNoMediaEngine::IsMuted() const {
  std::lock_guard lock(mu_);
  return muted_;
}

Roe<void> LiveNoMediaEngine::SetCameraEnabled(const bool enabled, int /*display_rotation_degrees*/) {
  if (enabled) {
    return Error("this session carries no media");
  }
  return {};
}

MediaEngineHealth LiveNoMediaEngine::HealthSnapshot() const {
  MediaEngineHealth health;
  health.engine_running = IsActive();
  return health;
}

} // namespace pp::live
