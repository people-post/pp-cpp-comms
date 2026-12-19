#pragma once
// The platform's half of AudioSession (AudioSession.h): the entry points whose work depends on the phone's audio
// system. Each platform's backend gives one (NativeAudioSessionPlatform: iOS's IosAudioSession on AVFoundation,
// Android's AndroidAudioSession on the host's ports, the desktop's that has nothing to manage), and AudioSession's
// functions call it. Tests put another in its place (SetAudioSessionPlatformForTest): the same iOS or Android logic on
// an emulated phone (audio-resilience B4, AR004).

#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "media/AudioOwnerTarget.h"
#include "media/AudioSession.h"
#include "media/MicPermission.h"
#include "media/types/Names.h"

namespace pp::media {

/** What one of the audio owner's session steps did. */
struct SessionStepResult {
  bool ok = true;
  /** Refused for priority (iOS: InsufficientPriority, '!pri'): another session outranks ours now (R14). */
  bool priority = false;
  /** The OS's error code, when it failed. */
  long code = 0;
  /** After a category step: the session takes the new settings only at its next activation (iOS: a mixable session
   *  made non-mixable stays mixable until setActive:YES), so the walk activates next even when the session is active. */
  bool renew_activation = false;
};

/**
 * What a platform does for each of AudioSession's platform entry points; the defaults are a machine with no session
 * to manage (desktop). Each entry point's contract is AudioSession.h's.
 */
class AudioSessionPlatform {
public:
  virtual ~AudioSessionPlatform() = default;

  // The audio owner's ordered steps (AR015, DESIGN § Reconciliation: ordered steps toward the target). A platform that
  // takes them (TakesSteps) is walked by the owner, one step at a time on its thread: the category, the activation,
  // the output, the deactivation. One that does not is served through the entry points below as before (ao5 moves
  // Android and the desktop to the steps).

  virtual bool TakesSteps() { return false; }
  /** Sets the session's category, mode and options (it may stay active). */
  virtual SessionStepResult SetSessionCategory(const audio_owner::SessionShape& /*shape*/) { return {}; }
  /**
   * Activates the session for `shape` (its category set by the step before). A refusal for priority is returned, with
   * the call held as an interruption (the retry chain's backoff), for the owner's repair and priority retries.
   */
  virtual SessionStepResult ActivateSession(const audio_owner::SessionShape& /*shape*/) { return {}; }
  /** Applies the output the person chose (it is one of Outputs()). */
  virtual void ApplySessionOutput(AudioSession::AudioOutput /*output*/) {}
  /** The last step of an empty target: releases the session (a busy release retried, R9). */
  virtual void DeactivateSession() {}
  /** The outputs the device has now (read from the OS). */
  virtual std::vector<AudioSession::AudioOutput> Outputs() { return {}; }
  /** The session belongs to the system's call (CallKit, O2): a system call that is up is the call's own. */
  virtual bool SystemManaged() { return false; }
  /** An activation of our own that mixes with others (the ring's) still stands. */
  virtual bool OwnMixableActivationStands() { return false; }
  /** Lets our own mixable activation go (setActive:NO, a busy one retried within a bound); true when it went. */
  virtual bool LetGoOwnMixableActivation() { return false; }
  /** One try to take the call's session back after a refusal for priority (posted where the platform resumes). */
  virtual void ResumeForPriority() {}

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
