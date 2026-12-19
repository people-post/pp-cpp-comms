#pragma once
// Android's audio session logic, portable (audio-resilience B4, AR004): the audio owner's steps (AR015, ao5) as the
// call's audio mode and focus (the host's, set together) and its communication device (the speaker route), the call's
// audio focus as an interruption (AudioFocusInterruption), and the capture hints — over AndroidAudioSessionPort. The
// Android backend (AudioSession_Android.cpp) runs it on the app's host and SDL; tests run the same logic on an emulated
// phone.

#include "media/AudioFocusInterruption.h"
#include "media/AudioOwner.h"
#include "media/AudioSessionPlatform.h"
#include "media/ReconcileMismatch.h"
#include "media/MediaHost.h"
#include "media/SpeakerRouteRules.h"

#include <atomic>
#include <mutex>
#include <string>
#include "media/types/Names.h"

namespace pp::media {

/** What AndroidAudioSession asks of the phone. Any thread. */
class AndroidAudioSessionPort {
public:
  virtual ~AndroidAudioSessionPort() = default;
  /** The host's ports (the app's activity owns AudioManager). */
  virtual MediaHost Host() = 0;
  /** SDL's capture hints: the communications stream role and the voice-communication input preset, or none. */
  virtual void SetCaptureHints(bool communications) = 0;
  /** A microphone endpoint is open in the process (MicEndpoints). */
  virtual bool AnyMicEndpointOpen() = 0;
  /** The app's permission to record (RECORD_AUDIO). */
  virtual MicPermission RecordPermission() = 0;
};

class AndroidAudioSession final : public AudioSessionPlatform {
public:
  /** What can outlive a call (audio-resilience B2's ledger), read for tests. */
  struct State {
    bool session_active = false;
    bool speakerphone = false;
    RoutedSpeaker routed = RoutedSpeaker::Unknown;
    bool focus_lost_for_good = false;
  };

  explicit AndroidAudioSession(AndroidAudioSessionPort& port) : port_(port) {}
  ~AndroidAudioSession() override { lane_.Close(); }
  AndroidAudioSession(const AndroidAudioSession&) = delete;
  AndroidAudioSession& operator=(const AndroidAudioSession&) = delete;

  // The audio owner's steps (AudioSessionPlatform; AR015). The live session (a call, its ringback) is the call's mode
  // and focus (the category step), marked active (the activation) and routed (the output). The ring and voice clips
  // have nothing to set: SDL opens their playback with the media role (speaker, media volume), and no call screen owns
  // the session.
  SessionStepResult SetSessionCategory(const audio_owner::SessionShape& shape) override;
  SessionStepResult ActivateSession(const audio_owner::SessionShape& shape) override;
  void ApplySessionOutput(AudioSession::AudioOutput output) override;
  void DeactivateSession() override;
  std::vector<AudioSession::AudioOutput> Outputs() override;

  bool SupportsSpeakerToggle() override { return QueryHasEarpieceRoute(); }
  AudioSession::AudioOutput CurrentOutput() override;
  std::string RouteStateForLog() override;
  bool SpeakerToggleNeedsDeviceReopen() override { return true; }
  bool MicNotOpenHintApplies() override { return true; }
  bool HasOwnMic() override { return true; }
  MicPermission RecordPermission() override { return port_.RecordPermission(); }
  int OpusEncoderComplexity() override { return 5; }
  int CaptureOpenAttemptCount() override { return 4; }
  int CaptureOpenRetryDelayMs(int attempt_index) override;
  int CaptureReopenSettleDelayMs() override { return 150; }
  void ApplyCaptureAudioHints() override;
  void ClearCaptureAudioHints() override { port_.SetCaptureHints(false); }
  /** The host's focus notice (its main thread): what it means for the call runs on the owner's thread. */
  void NotifyHostCallAudioFocus(int focus_change) override;
  /** The app came to the front: the focus is asked for again, on the owner's thread. */
  void NotifyHostResumed() override;
  /** The reconciliation's read-back and its repairs, on the owner's thread (the caller waits for it); the route repair it
   *  returns runs there too, from inside the caller's route-change window (the mic closed). */
  void Reconcile(int64_t now_ms, std::function<void()> route_repair_due) override;
  void RepairRoute() override;
  void EndReconcile(int64_t now_ms) override;

  /** Nothing of this session's runs on the owner's thread once this returns (the destructor's first step). */
  void Close() { lane_.Close(); }

  State StateForTest() const;

private:
  /** The live session ends: the route back on the earpiece, the call's mode and focus let go. */
  void EndLiveSession();
  void RouteSpeakerLocked(bool on);
  void ApplySpeakerphoneLocked(bool on);
  /** The call's mode and focus on or off (the host's); true when the host took the call. */
  bool ApplyVoipModeLocked(bool active);
  void RestoreCallRouteLocked();
  bool TakeFocusStepLocked(AudioFocusInterruption::Step step);
  void RetakeFocusIfLost(const char* why);
  bool QueryHasEarpieceRoute();
  /** True when the route needs RepairRoute. */
  bool ReconcileOnOwner(int64_t now_ms);
  /** The host's focus notice, on the owner's thread. */
  void TakeFocusChange(int focus_change);

  AndroidAudioSessionPort& port_;
  /** The notices' follow-ups and the reconciliation, on the owner's thread (AR015, ao6). Closed first. */
  AudioOwner::Lane lane_;
  std::atomic<bool> reconcile_queued_{false}; // a reconcile step posted and not run yet: the next tick's ask joins it

  /** The live session's output as the owner's output step set it: the speaker or the earpiece. Focus back and the
   *  reconciliation put it back. */
  std::atomic<bool> speakerphone_{false};
  /** Where the call is heard, as the reconciliation last read it (AudioSession::AudioOutput); Unknown between calls. */
  std::atomic<int> last_output_{0};
  std::atomic<bool> session_active_{false};
  /**
   * The speaker route: every MediaHost::set_speakerphone call and `routed_` under one lock. Every change is on the audio
   * owner's thread since ao6 (its steps, the reconciliation's repair, focus back); the lock keeps the reads of other
   * threads (RouteStateForLog, StateForTest) whole. Lock order: focus_mu_, then route_mu_; nothing but the host's call
   * runs under it (the host posts focus changes to its main looper, never calls back into it synchronously).
   */
  mutable std::mutex route_mu_;
  /** What the route was last set to here, under route_mu_; set only when the host's call went through. The output step
   *  routes again only when it differs from the output (SpeakerRouteRules.h). */
  RoutedSpeaker routed_ = RoutedSpeaker::Unknown;
  /** The output step routed in this live session (under route_mu_): its first routes whatever `routed_` says. */
  bool routed_this_session_ = false;
  /**
   * The call's audio focus as an interruption. Its lock also keeps a focus coming back (the main thread) from putting
   * the call's route back after Deactivate let it go.
   */
  mutable std::mutex focus_mu_;
  AudioFocusInterruption focus_; // under focus_mu_
  /**
   * The reconciliation (AR006), under focus_mu_: the focus lost and the take observed over (asked again, with
   * backoff); the call's mode not the OS's mode (set again); a phone call observed that nothing told the call of (no
   * focus to lose: it was refused or not granted yet) — the call is put on hold, and taken off it when the phone call
   * is over.
   */
  ReconcileMismatch focus_lost_{"focus", "held"};
  ReconcileMismatch mode_lost_{"session", "mode in_communication"};
  ReconcileMismatch route_lost_{"route", "the call's choice"};
  bool held_for_phone_call_ = false;
  /** Cached: distinct earpiece vs loudspeaker (false on most tablets). -1 unknown, 0 no, 1 yes. */
  std::atomic<int> has_earpiece_{-1};
};

} // namespace pp::media
