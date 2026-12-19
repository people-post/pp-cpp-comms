#pragma once
// The platform's half of AudioSession (AudioSession.h): the entry points whose work depends on the phone's audio
// system. Each platform's backend gives one (NativeAudioSessionPlatform: iOS's IosAudioSession on AVFoundation,
// Android's AndroidAudioSession on the host's ports, the desktop's that has nothing to manage), and AudioSession's
// functions call it. Tests put another in its place (SetAudioSessionPlatformForTest): the same iOS or Android logic on
// an emulated phone (audio-resilience B4, AR004).

#include <cstdint>
#include <functional>
#include <string>
#include "media/AudioSession.h"
#include "media/MicPermission.h"
#include "media/types/Names.h"

namespace pp::media {

/**
 * What a platform does for each of AudioSession's platform entry points; the defaults are a machine with no session
 * to manage (desktop). Each entry point's contract is AudioSession.h's.
 */
class AudioSessionPlatform {
public:
  virtual ~AudioSessionPlatform() = default;

  /** The live session: each VoipHold applies it (the first activates); the last hold let go deactivates it. */
  virtual void ActivateForVoip() {}
  virtual void Deactivate() {}
  virtual void CancelPendingDeactivate() {}
  virtual void SetSystemManaged(bool /*managed*/) {}
  virtual void NotifySystemActivation(bool /*active*/) {}
  virtual void NotifyHostCallAudioFocus(int /*focus_change*/) {}
  virtual void NotifyHostResumed() {}

  virtual void ActivateForVoicePlayback() {}
  virtual void ActivateForVoiceRecording() {}
  virtual void ReleaseVoice() {}
  virtual void ActivateForRing() {}
  virtual void ReleaseRing() {}

  virtual bool SupportsSpeakerToggle() { return false; }
  virtual bool IsSpeakerphoneOn() { return false; }
  virtual AudioSession::AudioOutput CurrentOutput() { return AudioSession::AudioOutput::Unknown; }
  virtual std::string RouteStateForLog() { return {}; }
  virtual void SetSpeakerphoneOn(bool /*on*/) {}
  virtual void ForgetSpeakerChoice() {}
  virtual bool SpeakerToggleNeedsDeviceReopen() { return false; }

  virtual void NotifyVoiceProcessingStarted(double /*sample_rate*/, int /*channels*/, int /*bypass*/, int /*agc*/) {}
  virtual bool MicNotOpenHintApplies() { return false; }
  virtual bool HasOwnMic() { return false; }
  /** The recording permission as the phone has it (AudioSession::RecordPermission); the desktop's is the OS's. */
  virtual MicPermission RecordPermission() { return MicPermissionState(); }
  /** One reconcile step (AudioSession::Reconcile); returns a route repair to run around the devices, or nothing. */
  virtual std::function<void()> Reconcile(int64_t /*now_ms*/) { return {}; }
  virtual void EndReconcile(int64_t /*now_ms*/) {}
  virtual void NoteToneStreamClosed(const char* /*holder*/, int64_t /*since_stop_ms*/) {}

  virtual int OpusEncoderComplexity() { return 8; }
  virtual int CaptureOpenAttemptCount() { return 1; }
  virtual int CaptureOpenRetryDelayMs(int /*attempt_index*/) { return 0; }
  virtual int CaptureReopenSettleDelayMs() { return 0; }
  virtual void ApplyCaptureAudioHints() {}
  virtual void ClearCaptureAudioHints() {}
};

/** The platform's own (its backend file defines it); lives for the process. */
AudioSessionPlatform& NativeAudioSessionPlatform();

/** The one AudioSession's functions and the audio owner (AudioOwner) call: the test's while one is set, else the native. */
AudioSessionPlatform& CurrentAudioSessionPlatform();

/**
 * Tests: AudioSession's platform entry points go to `platform` instead of the native one until it is set back to null.
 * The caller keeps it alive until then. Set it between calls (no live session), not while one runs. Returns once the
 * audio owner has run every step posted before and published what `platform` has (AudioOwner::PlatformChanged).
 */
void SetAudioSessionPlatformForTest(AudioSessionPlatform* platform);

} // namespace pp::media
