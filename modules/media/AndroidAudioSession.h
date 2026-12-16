#pragma once
// Android's audio session logic, portable (audio-resilience B4, AR004): the call's audio mode and speaker route through
// the host, the call's audio focus as an interruption (AudioFocusInterruption), and the capture hints — over
// AndroidAudioSessionPort. The Android backend (AudioSession_Android.cpp) runs it on the app's host and SDL; tests run
// the same logic on an emulated phone.

#include "media/AudioFocusInterruption.h"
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

  void ActivateForVoip() override;
  void Deactivate() override;
  // Voice messages: SDL opens playback with the media role (speaker, media volume) and capture needs no switch; there
  // is no call screen owning the session: those entry points keep the defaults.
  bool SupportsSpeakerToggle() override { return QueryHasEarpieceRoute(); }
  bool IsSpeakerphoneOn() override { return speakerphone_.load(); }
  AudioSession::AudioOutput CurrentOutput() override;
  std::string RouteStateForLog() override;
  void SetSpeakerphoneOn(bool on) override;
  void ForgetSpeakerChoice() override;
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
  void NotifyHostCallAudioFocus(int focus_change) override;
  void NotifyHostResumed() override { RetakeFocusIfLost("app in front"); }
  std::function<void()> Reconcile(int64_t now_ms) override;
  void EndReconcile(int64_t now_ms) override;

  State StateForTest() const;

private:
  void RouteSpeakerLocked(bool on);
  void ApplySpeakerphoneLocked(bool on);
  void ApplyVoipModeLocked(bool active);
  void RestoreCallRouteLocked();
  bool TakeFocusStepLocked(AudioFocusInterruption::Step step);
  void RetakeFocusIfLost(const char* why);
  bool QueryHasEarpieceRoute();

  AndroidAudioSessionPort& port_;

  /** The call's speaker choice: default earpiece; kept across Deactivate (a media rebuild), cleared when the call ends. */
  std::atomic<bool> speakerphone_{false};
  /** Where the call is heard, as the reconciliation last read it (AudioSession::AudioOutput); Unknown between calls. */
  std::atomic<int> last_output_{0};
  std::atomic<bool> session_active_{false};
  /**
   * The speaker route: every MediaHost::set_speakerphone call and `routed_` under one lock, from the engine's capture
   * thread (ActivateForVoip, under MediaEngine's g_audio_session_mu), the ringback thread, the UI thread and the main
   * thread (focus back, under focus_mu_). Lock order: g_audio_session_mu, then focus_mu_, then route_mu_; nothing but
   * the host's call runs under it (the host posts focus changes to its main looper, never calls back into it
   * synchronously).
   */
  mutable std::mutex route_mu_;
  /** What the route was last set to here, under route_mu_; set only when the host's call went through. The next
   *  activation routes again when it differs from the choice. */
  RoutedSpeaker routed_ = RoutedSpeaker::Unknown;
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
