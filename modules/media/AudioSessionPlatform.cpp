#include "media/AudioSessionPlatform.h"

#include "media/AudioSession.h"

#include <atomic>
#include "media/types/Names.h"

namespace pp::media {

namespace {

std::atomic<AudioSessionPlatform*> g_for_test{nullptr};

AudioSessionPlatform& Platform() {
  AudioSessionPlatform* const for_test = g_for_test.load(std::memory_order_acquire);
  return for_test != nullptr ? *for_test : NativeAudioSessionPlatform();
}

} // namespace

void SetAudioSessionPlatformForTest(AudioSessionPlatform* const platform) {
  g_for_test.store(platform, std::memory_order_release);
}

namespace AudioSession {

void ActivateForVoip() {
  Platform().ActivateForVoip();
}

void Deactivate() {
  Platform().Deactivate();
}

void CancelPendingDeactivate() {
  Platform().CancelPendingDeactivate();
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
