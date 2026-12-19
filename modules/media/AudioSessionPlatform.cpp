#include "media/AudioSessionPlatform.h"

#include "media/AudioOwner.h"
#include "media/AudioSession.h"

#include <atomic>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "media/types/Names.h"

namespace pp::media {

namespace {

std::atomic<AudioSessionPlatform*> g_for_test{nullptr};

AudioSessionPlatform& Platform() {
  return CurrentAudioSessionPlatform();
}

AudioOwner& Owner() {
  return AudioOwner::Instance();
}

} // namespace

AudioSessionPlatform& CurrentAudioSessionPlatform() {
  AudioSessionPlatform* const for_test = g_for_test.load(std::memory_order_acquire);
  return for_test != nullptr ? *for_test : NativeAudioSessionPlatform();
}

void SetAudioSessionPlatformForTest(AudioSessionPlatform* const platform) {
  g_for_test.store(platform, std::memory_order_release);
  Owner().PlatformChanged();
}

namespace AudioSession {

// The live session's holds, the ring and the clips are the audio owner's claims (AudioOwner, AR015): each function
// posts its step to the owner and waits for it, as it waited for the OS before (ao3).

VoipHold VoipHold::Take(std::string holder) {
  const AudioOwner::ClaimKind kind =
      holder == "ringback" ? AudioOwner::ClaimKind::Ringback : AudioOwner::ClaimKind::Call;
  return VoipHold(Owner().TakeAndWait(kind, std::move(holder)));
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
  if (id != 0) {
    Owner().ReleaseAndWait(id);
  }
}

std::vector<std::string> VoipHolders() {
  return Owner().VoipHolders();
}

void CancelPendingDeactivate() {
  Platform().CancelPendingDeactivate();
}

void ReapplyVoip() {
  Owner().ReapplyVoipAndWait();
}

// Called on the caller's thread as before: CallKit's activation is waited for inside the owner's step (the live
// session's activation). Each tells the owner to publish again.

void SetSystemManaged(const bool managed) {
  Platform().SetSystemManaged(managed);
  Owner().NoteChanged();
}

void NotifySystemActivation(const bool active) {
  Platform().NotifySystemActivation(active);
  Owner().NoteChanged();
}

void NotifyHostCallAudioFocus(const int focus_change) {
  Platform().NotifyHostCallAudioFocus(focus_change);
  Owner().NoteChanged();
}

void NotifyHostResumed() {
  Platform().NotifyHostResumed();
  Owner().NoteChanged();
}

void ActivateForVoicePlayback() {
  Owner().ClipAndWait(AudioOwner::ClipUse::Play);
}

void ActivateForVoiceRecording() {
  Owner().ClipAndWait(AudioOwner::ClipUse::Record);
}

void ReleaseVoice() {
  Owner().ClipAndWait(std::nullopt);
}

void ActivateForRing() {
  Owner().RingAndWait(true);
}

void ReleaseRing() {
  Owner().RingAndWait(false);
}

// The screen's reads: what the owner published (I5), never the OS.

bool SupportsSpeakerToggle() {
  return Owner().Read()->supports_speaker_toggle;
}

bool IsSpeakerphoneOn() {
  return Owner().Read()->speaker_on;
}

AudioOutput CurrentOutput() {
  return Owner().Read()->output;
}

std::string RouteStateForLog() {
  return Owner().Read()->route_for_log;
}

// The speaker choice is the Call claim's output choice (AudioOwner::SetOutputChoice, ao4), applied before these return
// as before: a product runs them inside MediaEngine::RequestAudioRouteChange, whose window closes the call's mic around
// the route change (Android).

void SetSpeakerphoneOn(const bool on) {
  Owner().SetOutputChoiceAndWait(on ? AudioOutput::Speaker : AudioOutput::Earpiece);
}

void ForgetSpeakerChoice() {
  Owner().SetOutputChoiceAndWait(std::nullopt);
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

bool VoiceUnitStopsWithSession() {
  return Platform().VoiceUnitStopsWithSession();
}

MicPermission RecordPermission() {
  return Platform().RecordPermission();
}

void Reconcile(const int64_t now_ms, std::function<void()> route_repair_due) {
  Platform().Reconcile(now_ms, std::move(route_repair_due)); // the step publishes what it read back
}

void RepairRoute() {
  Platform().RepairRoute();
  Owner().NoteChanged();
}

void EndReconcile(const int64_t now_ms) {
  Platform().EndReconcile(now_ms);
  Owner().NoteChanged();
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
