#pragma once
// iOS's audio session logic, portable (audio-resilience B4, AR004): activation and deactivation with their busy
// retries, the interruption's resume and its retry chain, the CallKit-owned path, voice clips and the speaker route —
// over IosAudioSessionPort, the AVFoundation / UIKit / dispatch calls it makes and the notifications it gets. The iOS
// backend (AudioSession_Ios.mm) runs it on AVFoundation; tests run the same logic on an emulated phone.

#include "media/AudioSessionPlatform.h"
#include "common/ShareableLine.h"
#include "media/ReconcileMismatch.h"
#include "media/ResumeRetryChain.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include "media/types/Names.h"

namespace pp::media {

/** AVAudioSessionRouteChangeReason, as the port reports it. */
enum class IosRouteChangeReason {
  Unknown,
  NewDeviceAvailable,
  OldDeviceUnavailable,
  CategoryChange,
  Override,
  WakeFromSleep,
  NoSuitableRouteForCategory,
  RouteConfigurationChange,
};

/** AVAudioSessionPort types, as the port reports them (a port's name never leaves the developer log). */
enum class IosPortType {
  None,
  Receiver,
  Speaker,
  Headphones,
  BluetoothHfp,
  BluetoothA2dp,
  BluetoothLe,
  UsbAudio,
  LineOut,
  Hdmi,
  AirPlay,
  CarAudio,
  BuiltInMic,
  HeadsetMic,
  Other,
};

/** What IosAudioSession asks of the phone. Every call may come from any thread unless it says otherwise. */
class IosAudioSessionPort {
public:
  enum class Category { PlayAndRecord, Playback };
  enum class Mode { VoiceChat, Default };
  /** AVAudioSessionCategoryOptions the logic uses, as bits. */
  enum Option : uint32_t {
    kAllowBluetoothHfp = 1u << 0,
    kAllowBluetoothA2dp = 1u << 1,
    kDefaultToSpeaker = 1u << 2,
    kMixWithOthers = 1u << 3,
    kDuckOthers = 1u << 4,
  };
  /** An AVAudioSession call's outcome: its NSError's code (0 without one), and whether it was IsBusy. */
  struct Result {
    bool ok = true;
    long code = 0;
    bool busy = false;
  };
  /** The session's settings as the OS has them now: anyone in the process may have set them (D8). A category or a mode
   *  the logic never sets reads as nullopt; only the option bits above are read. */
  struct Settings {
    std::optional<Category> category;
    std::optional<Mode> mode;
    uint32_t options = 0;
  };

  virtual ~IosAudioSessionPort() = default;

  /** The notifications (interruption, route change, app state, protected data, media services reset) start reaching
   *  the session's On* entry points, and the app's state is read once (OnInitialAppState). Called once. */
  virtual void InstallObservers() = 0;

  virtual Result SetCategory(Category category, uint32_t options) = 0;
  /** setCategory:mode:options: in one call (voice clips). */
  virtual Result SetCategoryWithMode(Category category, Mode mode, uint32_t options) = 0;
  virtual Result SetMode(Mode mode) = 0;
  virtual Result SetPreferredSampleRate(double hz) = 0;
  virtual Result SetPreferredIoBufferDuration(double seconds) = 0;
  /** setActive:YES, or setActive:NO with NotifyOthersOnDeactivation. */
  virtual Result SetActive(bool active) = 0;
  /** overrideOutputAudioPort: Speaker, or None. */
  virtual Result OverrideOutputToSpeaker(bool speaker) = 0;
  /** What the session's category, mode and options are now (the reconciliation's read-back). */
  virtual Settings ReadSettings() = 0;
  virtual bool OtherAudioPlaying() = 0;
  /** The app's permission to record (AVAudioSession's recordPermission). */
  virtual MicPermission RecordPermission() = 0;
  virtual bool SecondaryAudioShouldBeSilencedHint() = 0;

  /** The current route's first output. */
  virtual IosPortType OutputPort() = 0;
  /** For log lines only: every output as `Type:Name,…`, the category and mode names, the options, and the route's
   *  details (`category=… mode=… options=… output=… input=… mic=… sr=… io_ms=… in_latency_ms=… other_audio=…`). */
  virtual std::string OutputsForLog() = 0;
  virtual std::string CategoryForLog() = 0;
  virtual std::string ModeForLog() = 0;
  virtual unsigned long CategoryOptionsForLog() = 0;
  virtual std::string RouteDetailsForLog() = 0;
  /** The device console (NSLog), apart from the app's file log. */
  virtual void ConsoleLog(const std::string& text) = 0;
  /** Seconds since boot, in ms (NSProcessInfo systemUptime). */
  virtual int64_t UptimeMs() = 0;

  /** The one serial resume queue: `fn` runs after everything posted before it, never two at once. */
  virtual void PostResume(std::function<void()> fn) = 0;
  virtual void PostResumeAfter(std::chrono::milliseconds delay, std::function<void()> fn) = 0;
  /** A concurrent queue, after `delay` (a deactivation's busy retry). */
  virtual void PostAfter(std::chrono::milliseconds delay, std::function<void()> fn) = 0;
  /** A background queue (a log line that reads the session). */
  virtual void PostBackground(std::function<void()> fn) = 0;
  /** Nothing posted runs any more once this returns (the session is going; tests only). */
  virtual void Quiesce() {}
};

class IosAudioSession final : public AudioSessionPlatform {
public:
  using AppState = ResumeRetryChain::AppState;

  struct Options {
    /** How long ActivateForVoip waits for CallKit's activation before taking the session itself. */
    std::chrono::milliseconds system_activation_wait{3000};
  };

  /** What can outlive a call (audio-resilience B2's ledger), read for tests. */
  struct State {
    bool session_active = false;
    uint64_t session_gen = 0;
    bool voice_active = false;
    bool voice_playback = false;
    bool ring_active = false;
    bool system_managed = false;
    bool system_active = false;
    bool speakerphone = false;
  };

  explicit IosAudioSession(IosAudioSessionPort& port) : IosAudioSession(port, Options{}) {}
  IosAudioSession(IosAudioSessionPort& port, Options options);
  ~IosAudioSession() override;
  IosAudioSession(const IosAudioSession&) = delete;
  IosAudioSession& operator=(const IosAudioSession&) = delete;

  void ActivateForVoip() override;
  void Deactivate() override;
  void CancelPendingDeactivate() override;
  void SetSystemManaged(bool managed) override;
  void NotifySystemActivation(bool active) override;
  void ActivateForVoicePlayback() override;
  void ActivateForVoiceRecording() override;
  void ReleaseVoice() override;
  void ActivateForRing() override;
  void ReleaseRing() override;
  bool SupportsSpeakerToggle() override { return true; }
  bool IsSpeakerphoneOn() override { return speakerphone_.load(); }
  AudioSession::AudioOutput CurrentOutput() override;
  std::string RouteStateForLog() override;
  void SetSpeakerphoneOn(bool on) override;
  void ForgetSpeakerChoice() override { SetSpeakerphoneOn(false); }
  bool SpeakerToggleNeedsDeviceReopen() override { return false; }
  void NotifyVoiceProcessingStarted(double sample_rate, int channels, int bypass, int agc) override;
  bool MicNotOpenHintApplies() override { return true; }
  bool HasOwnMic() override { return true; }
  MicPermission RecordPermission() override { return port_.RecordPermission(); }
  /** Posts the check of the session's settings to the resume queue (ReconcileSettings). */
  std::function<void()> Reconcile(int64_t now_ms) override;
  void EndReconcile(int64_t now_ms) override;
  void NoteToneStreamClosed(const char* holder, int64_t since_stop_ms) override;
  int OpusEncoderComplexity() override { return 5; }

  // The audio owner's steps (AudioSessionPlatform; AR015).
  bool TakesSteps() override { return true; }
  SessionStepResult SetSessionCategory(const audio_owner::SessionShape& shape) override;
  SessionStepResult ActivateSession(const audio_owner::SessionShape& shape) override;
  void ApplySessionOutput(AudioSession::AudioOutput output) override;
  void DeactivateSession() override;
  std::vector<AudioSession::AudioOutput> Outputs() override;
  bool SystemManaged() override { return system_managed_.load(); }
  bool OwnMixableActivationStands() override { return mixable_active_.load(); }
  bool LetGoOwnMixableActivation() override;
  void ResumeForPriority() override;
  // The host keeps no call audio focus here: the session's interruptions come from AVAudioSession.

  // The notifications (IosAudioSessionPort::InstallObservers), on the thread that posts them.
  /** `reason`: AVAudioSessionInterruptionReasonKey's raw value, when the notification has one. */
  void OnInterruptionBegan(std::optional<unsigned long> reason);
  void OnInterruptionEnded();
  void OnRouteChange(IosRouteChangeReason reason);
  void OnAppState(AppState state);
  /** Protected data became available (true) or unavailable (false: a passcode-locked phone). */
  void OnProtectedData(bool available);
  void OnMediaServicesReset();
  /** The app's state and protected data read once at install: kept only where no notification was seen first. */
  void OnInitialAppState(AppState state, bool protected_data_available);

  State StateForTest() const;
  /** The retry chain runs. On the resume queue only (the chain's own thread), like every other read of it. */
  bool RetryChainRunningOnResumeQueue() const { return chain_.Running(); }

  /** A port type as a word (metrics and the developer log). */
  static logging::ShareWord PortWord(IosPortType port);

private:
  /** What resumed the session (call.audio_resume by=…). */
  enum class ResumeBy { Retry, Ended, Foreground, Route, Reset, Priority };
  struct ResumeAttempt;

  static logging::ShareWord ByWord(ResumeBy by);

  void InstallObserversOnce();
  void PostInterruptionBegan(std::chrono::steady_clock::time_point began_at, uint64_t gen);
  void PostResume(ResumeBy by, bool reapply);
  void ResumeSoonIfSessionFree();
  void LogRoute(const char* where);
  void LogConfigureFailure(const char* what, const IosAudioSessionPort::Result& result);
  void ApplyRoute(bool speaker_on);
  void ConfigureVoipSession();
  IosAudioSessionPort::Result ActivateLive();
  void EndLiveSession();
  void DeactivateAttempt(uint64_t gen, int attempts_left);
  ResumeAttempt TryResume(ResumeBy by, bool reapply);
  void LogAttempt(ResumeBy by, const ResumeAttempt& attempt, int failures = 0);
  void RunTick();
  void ScheduleTick();
  void BeginRetryChain(std::chrono::steady_clock::time_point began_at);
  void RunResume(ResumeBy by, bool reapply);
  /** A short holder's activation (a voice message, the incoming ring); `holder` is set when it took the session. */
  void ActivateShort(IosAudioSessionPort::Category category, uint32_t options, std::atomic<bool>& holder,
                     const char* what);
  /** A short holder lets go: the session is released once no other short holder has it and no call took it. */
  void ReleaseShort(std::atomic<bool>& holder);
  void ReconcileSettings(int64_t now_ms);

  IosAudioSessionPort& port_;
  const Options options_;
  std::once_flag observers_once_;

  /** The call's speaker choice: default earpiece; kept across Deactivate (a media rebuild), cleared when the call ends. */
  std::atomic<bool> speakerphone_{false};
  std::atomic<bool> session_active_{false};
  /** Voice messages hold the session (recording or playback); cleared by ReleaseVoice. */
  std::atomic<bool> voice_active_{false};
  /** The incoming ring holds the session (ActivateForRing); cleared by ReleaseRing. */
  std::atomic<bool> ring_active_{false};
  /** Our own activation that mixes with others (the ring's) stands: set when it succeeded, cleared by a live
   *  activation and by a release. */
  std::atomic<bool> mixable_active_{false};
  /** The voice session is for playing a voice message (set by ActivateForVoicePlayback, cleared by ReleaseVoice). */
  std::atomic<bool> voice_playback_{false};
  /** Bumped when a call's session starts (ActivateForVoip while not in use), by a voice activation and by
   *  CancelPendingDeactivate; a delayed Deactivate retry, a queued interruption and a resume give up once it changed. */
  std::atomic<uint64_t> session_gen_{0};
  /**
   * An interruption began while the session was not (yet) marked in use: set by the observer, cleared by
   * ActivateForVoip before its setActive:YES and read right after it marks the session in use (an interruption in that
   * window is real).
   */
  std::atomic<bool> began_before_marked_{false};
  /** Makes "still ours?" + setActive:NO atomic against a new activation / CancelPendingDeactivate. */
  mutable std::mutex session_mu_;
  /** CallKit owns the session (see SetSystemManaged); `system_active_` follows its didActivate / didDeactivate. Atomics:
   *  NotifyVoiceProcessingStarted reads them without session_mu_. */
  std::atomic<bool> system_managed_{false};
  std::atomic<bool> system_active_{false};
  /** An interruption ended CallKit's activation and no didActivate came since: the call's start does not wait for one
   *  (R7). Under session_mu_. */
  bool system_revoked_ = false;
  std::condition_variable system_cv_;
  /** UIApplication's state, from its notifications; read on the resume queue. Unknown until seen. */
  std::atomic<AppState> app_state_{AppState::Unknown};
  /** Protected data (a passcode-locked phone has none): 1 available, 0 not (locked), -1 not seen yet. */
  std::atomic<int> protected_data_{-1};
  /** The retry chain. Only ever touched on the resume queue (no lock). */
  ResumeRetryChain chain_;
  /**
   * The call's session rewritten by someone else (G3): what the call needs of it, not every setting it made (AR014).
   * Left alone after three repairs that changed nothing (the OS keeps that state itself). Only ever touched on the
   * resume queue.
   */
  ReconcileMismatch rewritten_{"session", "category play_and_record, output as chosen", 3};
};

} // namespace pp::media
