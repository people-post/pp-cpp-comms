#include "media/AudioSessionPlatform.h"

#include "media/AudioSession.h"

#include <atomic>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "media/types/Names.h"

namespace pp::media {

namespace {

std::atomic<AudioSessionPlatform*> g_for_test{nullptr};

AudioSessionPlatform& Platform() {
  AudioSessionPlatform* const for_test = g_for_test.load(std::memory_order_acquire);
  return for_test != nullptr ? *for_test : NativeAudioSessionPlatform();
}

/**
 * The live session's holds (AudioSession::VoipHold): the platform activates on each hold and deactivates when the last
 * goes. Its lock serializes the session's activations and releases (Android's lock order: this, then focus_mu_, then
 * route_mu_).
 */
struct VoipHolds {
  std::mutex mu;
  uint64_t next_id = 0;
  std::vector<std::pair<uint64_t, std::string>> held;
};

VoipHolds& TheVoipHolds() {
  static VoipHolds holds;
  return holds;
}

} // namespace

void SetAudioSessionPlatformForTest(AudioSessionPlatform* const platform) {
  g_for_test.store(platform, std::memory_order_release);
}

namespace AudioSession {

VoipHold VoipHold::Take(std::string holder) {
  VoipHolds& holds = TheVoipHolds();
  std::lock_guard lock(holds.mu);
  const uint64_t id = ++holds.next_id;
  holds.held.emplace_back(id, std::move(holder));
  // Every hold applies the session again: the first activates it; a later one finds it rewritten maybe (an SDL device
  // opened meanwhile).
  Platform().ActivateForVoip();
  return VoipHold(id);
}

VoipHold::VoipHold(VoipHold&& other) noexcept : id_(std::exchange(other.id_, 0)) {}

VoipHold& VoipHold::operator=(VoipHold&& other) noexcept {
  if (this != &other) {
    Release();
    id_ = std::exchange(other.id_, 0);
  }
  return *this;
}

VoipHold::~VoipHold() {
  Release();
}

void VoipHold::Release() {
  const uint64_t id = std::exchange(id_, 0);
  if (id == 0) {
    return;
  }
  VoipHolds& holds = TheVoipHolds();
  std::lock_guard lock(holds.mu);
  std::erase_if(holds.held, [id](const auto& held) { return held.first == id; });
  if (holds.held.empty()) {
    Platform().Deactivate();
    Platform().ClearCaptureAudioHints(); // a call's capture set them (AudioIo); the next one sets them again
  }
}

std::vector<std::string> VoipHolders() {
  VoipHolds& holds = TheVoipHolds();
  std::lock_guard lock(holds.mu);
  std::vector<std::string> out;
  out.reserve(holds.held.size());
  for (const auto& held : holds.held) {
    out.push_back(held.second);
  }
  return out;
}

void CancelPendingDeactivate() {
  Platform().CancelPendingDeactivate();
}

void ReapplyVoip() {
  VoipHolds& holds = TheVoipHolds();
  std::lock_guard lock(holds.mu);
  if (!holds.held.empty()) {
    Platform().ActivateForVoip();
  }
}

void SetSystemManaged(const bool managed) {
  Platform().SetSystemManaged(managed);
}

void NotifySystemActivation(const bool active) {
  Platform().NotifySystemActivation(active);
}

void NotifyHostCallAudioFocus(const int focus_change) {
  Platform().NotifyHostCallAudioFocus(focus_change);
}

void NotifyHostResumed() {
  Platform().NotifyHostResumed();
}

void ActivateForVoicePlayback() {
  Platform().ActivateForVoicePlayback();
}

void ActivateForVoiceRecording() {
  Platform().ActivateForVoiceRecording();
}

void ReleaseVoice() {
  Platform().ReleaseVoice();
}

void ActivateForRing() {
  Platform().ActivateForRing();
}

void ReleaseRing() {
  Platform().ReleaseRing();
}

bool SupportsSpeakerToggle() {
  return Platform().SupportsSpeakerToggle();
}

bool IsSpeakerphoneOn() {
  return Platform().IsSpeakerphoneOn();
}

AudioOutput CurrentOutput() {
  return Platform().CurrentOutput();
}

std::string RouteStateForLog() {
  return Platform().RouteStateForLog();
}

void SetSpeakerphoneOn(const bool on) {
  Platform().SetSpeakerphoneOn(on);
}

void ForgetSpeakerChoice() {
  Platform().ForgetSpeakerChoice();
}

bool SpeakerToggleNeedsDeviceReopen() {
  return Platform().SpeakerToggleNeedsDeviceReopen();
}

void NotifyVoiceProcessingStarted(const double sample_rate, const int channels, const int bypass, const int agc) {
  Platform().NotifyVoiceProcessingStarted(sample_rate, channels, bypass, agc);
}

bool MicNotOpenHintApplies() {
  return Platform().MicNotOpenHintApplies();
}

bool HasOwnMic() {
  return Platform().HasOwnMic();
}

MicPermission RecordPermission() {
  return Platform().RecordPermission();
}

std::function<void()> Reconcile(const int64_t now_ms) {
  return Platform().Reconcile(now_ms);
}

void EndReconcile(const int64_t now_ms) {
  Platform().EndReconcile(now_ms);
}

void NoteToneStreamClosed(const char* holder, const int64_t since_stop_ms) {
  Platform().NoteToneStreamClosed(holder, since_stop_ms);
}

int OpusEncoderComplexity() {
  return Platform().OpusEncoderComplexity();
}

int CaptureOpenAttemptCount() {
  return Platform().CaptureOpenAttemptCount();
}

int CaptureOpenRetryDelayMs(const int attempt_index) {
  return Platform().CaptureOpenRetryDelayMs(attempt_index);
}

int CaptureReopenSettleDelayMs() {
  return Platform().CaptureReopenSettleDelayMs();
}

void ApplyCaptureAudioHints() {
  Platform().ApplyCaptureAudioHints();
}

void ClearCaptureAudioHints() {
  Platform().ClearCaptureAudioHints();
}

} // namespace AudioSession
} // namespace pp::media
