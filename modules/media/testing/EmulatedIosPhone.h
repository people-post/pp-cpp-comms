#pragma once
// An emulated iPhone's audio system for the audio-resilience tests (B4, AR002): IosAudioSession — the same logic the
// iOS backend runs — over a model of the phone instead of AVFoundation. The model holds who has the audio (the app, a
// phone call, another app, the assistant), answers setActive as iOS's rules say, sends the notifications on a thread
// of its own, and moves the fault backend's units with the session: a take stops them (an endpoint open across it gives
// nothing until reopened), an activation starts them again. Every rule that is not Doc or Seen has a switch for each
// of its variants (IosRules; projects/audio-resilience/DESIGN.md § The emulator's rules).
//
// AudioSession is process-global: one emulated phone per process at a time. The phone installs its session as
// AudioSession's platform (SetAudioSessionPlatformForTest) for its life.

#include "media/AudioOwnerTarget.h"
#include "media/IosAudioSession.h"
#include "media/testing/FaultDeviceBackend.h"
#include "media/testing/TimedLane.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace pp::media::media_testing {

/** Who takes the audio from the app (D1). */
enum class IosTaker {
  /** Another app's non-mixable media, started from the foreground (R1). */
  OtherApp,
  /** A phone call (cellular, or another app's CallKit call). */
  PhoneCall,
  /** Siri: never sends "ended" (R2, Doc). */
  Assistant,
  /** A clock alarm. */
  Alarm,
  /** The route the session used went away (iOS 17+ `route_disconnected`): nobody holds the audio, no "ended" (R2). */
  RouteDisconnected,
};

/** How a take's "ended" comes when the app is in the foreground (R2's variants; "without shouldResume" is Ended:
 *  the session never reads it). */
enum class IosEnd { Ended, Late, Never };

/** R4: a mic opened while the app is in the background. */
enum class IosBackgroundMic { Fails, Silent, Works };

/** R11: a take that ended while the app was in the background, when the app comes back. */
enum class IosReturn {
  /** "Ended" arrives on the return. */
  EndedOnReturn,
  /** Only DidBecomeActive. */
  Nothing,
  /** Nothing arrives, and the session is the app's again without a setActive (the units run). */
  SilentlyOurs,
  /** "Ended" arrives at once, in the background (R4 then applies to the reopen); only DidBecomeActive on the return. */
  EndedInBackground,
};

/** R10 (D8): someone else in the process rewrites the session (SDL opening or closing a stream). */
enum class IosRewrite {
  /** Category Playback: no input; the capture units stop. */
  ToPlayback,
  /** PlayAndRecord with DefaultToSpeaker: the output moves to the speaker. */
  ToSpeaker,
  /** setActive:NO: the session is inactive, both units stop, nothing is sent. */
  Deactivated,
  /** PlayAndRecord without DefaultToSpeaker and the speaker override gone: the output moves to the earpiece. */
  ToEarpiece,
};

/**
 * What the OS reports of settings it keeps its own way, whatever the app set: a real phone may report a mode or
 * option bits of its choice (AR014). Reading only: the route and the units follow what was set.
 */
struct IosReports {
  /** The mode reads as one the session does not know ("other"). */
  bool mode_other = false;
  /** Option bits cleared from, and added to, what was set. */
  uint32_t options_cleared = 0;
  uint32_t options_added = 0;
};

/** R13: what CallKit's activation (didActivateAudioSession) does to the call's route. */
enum class IosCallKitRoute {
  /** The route stays as the app set it. */
  Kept,
  /** The call goes to the earpiece (CallKit's own default, whatever "default to speaker" says) and the override goes;
   *  the next override moves it. */
  ToEarpiece,
  /** The call goes to the earpiece, and iOS still counts the speaker override as set: the same override again
   *  changes nothing until another override is set in between. */
  ToEarpieceOverrideKept,
};

/** R14: how long a non-mixable activation stays refused for priority around a system call that is not the session's
 *  own (a product's call reported for a push). Each refuses while that call is up. */
enum class IosPriorityRefusal {
  /** Only while it is up. */
  WhileUp,
  /** Also for IosRules::priority_after_end after it ended. */
  AfterEnd,
  /** Also after it ended, while the session is still active from our own mixable activation (the ring's), until that
   *  activation is let go (setActive:NO). */
  WhileMixableActive,
};

/** R15: what a separate mic (no voice-processing unit) gives after a route change (the speaker override, a category
 *  option change), until it is reopened. */
enum class IosRouteMic { Works, Zeros, NearSilence, NoFrames };

/** R18: what a new device open does while the session's release (setActive:NO, R16's `deactivate_delay`) runs and the
 *  devices are being closed with it. */
enum class IosReleaseBusy {
  /** Opens go on. */
  Neither,
  /** An open fails ("audio devices are busy", G18) until the release returns. */
  Refuses,
  /** An open waits until the release returns, then goes on. */
  Delays,
};

/** R19 (Assumed, for ar5's phone): what a device start does while the session is not active (taken away, or
 *  deactivated by someone else in the process, D8). */
enum class IosStartInactive {
  /** The start succeeds and nothing flows: the unit calls back never, the mic gives nothing (the emulator's behaviour
   *  before R19). */
  NothingFlows,
  /** The start reports it: the voice unit's start and a separate mic's open fail with '!pla' (kSessionInactiveError's
   *  words), until the session is active again. */
  Reports,
};

/** The variants the emulator plays; the defaults are the documented behaviour, or the worst of the variants. R14–R17's
 *  defaults are the behaviour the emulator had before them: a case turns each on. */
struct IosRules {
  /** R2. */
  IosEnd end = IosEnd::Ended;
  std::chrono::milliseconds end_late{2000};
  /** R4. */
  IosBackgroundMic background_mic = IosBackgroundMic::Fails;
  /** R6: another app's media interrupts a CallKit-owned session too. */
  bool callkit_interrupted_by_other_app = false;
  /** R7: after a non-call interruption of a CallKit session, CallKit activates it again. */
  bool callkit_reactivates = false;
  /** R9: setActive:NO while a voice-processing unit runs fails IsBusy. */
  bool deactivate_busy_while_voice_unit = true;
  /** R11. */
  IosReturn on_return = IosReturn::EndedOnReturn;
  /** R13. */
  IosCallKitRoute callkit_route = IosCallKitRoute::Kept;
  /** R14. A refusal also fails the voice-processing unit's start and a separate mic's open, until an activation
   *  succeeds (an iPhone, G15: the unit refused for priority, then the separate devices found no device). */
  IosPriorityRefusal priority = IosPriorityRefusal::WhileUp;
  std::chrono::milliseconds priority_after_end{1500};
  /** R14: a system call reported during a live call interrupts the already active session (as a phone call takes it;
   *  its end sends "ended" as R2 says). False: the active session goes on. */
  bool system_call_disturbs_active = false;
  /** R15. */
  IosRouteMic route_mic = IosRouteMic::Works;
  /** R16: an OS read (the route, the settings) on another thread waits while setActive runs. */
  bool reads_wait_for_set_active = true;
  /** R16: setActive:NO takes this long (an iPhone, G18: a release of 1110 ms). */
  std::chrono::milliseconds deactivate_delay{0};
  /** R17: an external input (wired or Bluetooth headset) gates a quiet signal to near-silence
   *  (FaultScript::SetInputGate). */
  bool external_input_gates = false;
  /** R18. */
  IosReleaseBusy release_busy = IosReleaseBusy::Neither;
  /** R19. */
  IosStartInactive start_inactive = IosStartInactive::NothingFlows;
};

/** AVAudioSession error codes the model answers with. */
inline constexpr long kIosErrorCannotInterruptOthers = 560557684; // '!int'
inline constexpr long kIosErrorInsufficientPriority = 561017449;  // '!pri'
inline constexpr long kIosErrorIsBusy = 560030580;                // '!act'

class EmulatedIosPhone final : public IosAudioSessionPort {
public:
  using AppState = IosAudioSession::AppState;

  /** What the model holds now (tests read it). */
  struct Snapshot {
    /** The app's session is active. */
    bool active = false;
    /** Who has the audio, when someone else does. */
    std::optional<IosTaker> holder;
    /** The category was set since start or the last reset. */
    bool category_set = false;
    Category category = Category::PlayAndRecord;
    Mode mode = Mode::Default;
    uint32_t options = 0;
    bool speaker_override = false;
    IosPortType output = IosPortType::Speaker;
    AppState app = AppState::Active;
    int set_active_calls = 0;
    int set_category_calls = 0;
    /** R15: how many times a route change silenced a separate mic (its variant applied). */
    int route_mic_silenced = 0;
  };

  /** A phone whose devices are `script`'s (FaultDeviceBackend); its session is AudioSession's until destroyed. */
  explicit EmulatedIosPhone(FaultScript& script, IosRules rules = {}, IosAudioSession::Options options = {});
  ~EmulatedIosPhone() override;
  EmulatedIosPhone(const EmulatedIosPhone&) = delete;
  EmulatedIosPhone& operator=(const EmulatedIosPhone&) = delete;

  IosAudioSession& Session() { return *session_; }
  /** The session's retry chain runs, read on the owner's thread (the chain's), after what is queued there. */
  bool RetryChainRunning();
  Snapshot Read() const;
  /** The console lines the session wrote (IosAudioSessionPort::ConsoleLog). */
  std::vector<std::string> ConsoleLines() const;
  /** Until every notification and resume step due within 500 ms has run (false: not within `within`). A running
   *  retry chain's ticks (1.5 s apart) do not hold it. */
  bool Settle(std::chrono::milliseconds within = std::chrono::milliseconds(2000));

  // The phone's events. Each changes the model at once; its notifications follow on the phone's threads.

  /** D1: `taker` takes the audio. False when the model refuses it: another app from the background cannot interrupt
   *  the app in the foreground (R3 for that app), and a CallKit-owned session is not interrupted by another app's
   *  media (R6, unless the variant says it is). */
  bool TakeBegins(IosTaker taker);
  /** D2: the take is over; the "ended" follows R2 (foreground) or R11 (background). No-op without a take. `ended`
   *  false: this take sends no "ended" at all, whatever the rules say (the lab's `other_app_audio stop no_end`). */
  void TakeEnds(bool ended = true);
  /** D5: the app's state; a return to Active may deliver what R11 says. Background opens of the mic follow R4. */
  void SetAppState(AppState state);
  /** D3: wired headphones or a Bluetooth headset come (true) or go. */
  void PlugWired(bool plugged);
  void ConnectBluetooth(bool connected);
  /** D4 (R8): every session setting is gone, the session inactive, the units stopped. */
  void ResetMediaServices();
  /** D8 (R10). */
  void RewriteSession(IosRewrite rewrite);
  /** From now on ReadSettings reports `reports` over what was set. */
  void SetReports(IosReports reports);
  /** O2: CallKit activates (didActivateAudioSession) or deactivates the session. */
  void CallKitActivates();
  void CallKitDeactivates();
  /**
   * D9: a system call that the session may not be given for is reported (a product reports one for every VoIP push),
   * of `kind`; R14 applies while it is up, and after it as the rules say. `CallsOwn` is the call's own (O2: CallKit
   * gives the session through it, CallKitActivates) and refuses nothing. The product's notice to the audio owner is not
   * this: it does not exist yet (ao4), and the code learns of the call only from refusals.
   */
  void SystemCallReported(audio_owner::SystemCallKind kind);
  /** D9: the system call ended (the product ended it, or the person answered or declined it). No-op without one. */
  void SystemCallEnded();
  /** The app's permission to record (Granted until set). */
  void SetRecordPermission(MicPermission permission) { record_permission_.store(permission); }

  // IosAudioSessionPort.
  void InstallObservers() override;
  Result SetCategory(Category category, uint32_t options) override;
  Result SetCategoryWithMode(Category category, Mode mode, uint32_t options) override;
  Result SetMode(Mode mode) override;
  Result SetPreferredSampleRate(double hz) override;
  Result SetPreferredIoBufferDuration(double seconds) override;
  Result SetActive(bool active) override;
  Result OverrideOutputToSpeaker(bool speaker) override;
  Settings ReadSettings() override;
  bool OtherAudioPlaying() override;
  MicPermission RecordPermission() override { return record_permission_.load(); }
  bool SecondaryAudioShouldBeSilencedHint() override;
  IosPortType OutputPort() override;
  std::string OutputsForLog() override;
  std::string CategoryForLog() override;
  std::string ModeForLog() override;
  unsigned long CategoryOptionsForLog() override;
  std::string RouteDetailsForLog() override;
  void ConsoleLog(const std::string& text) override;
  int64_t UptimeMs() override;
  void Quiesce() override;

private:
  struct Model;

  /** On the main lane: a notification to the session. */
  void Notify(std::chrono::milliseconds delay, std::function<void(IosAudioSession&)> fn);
  /** Under mu_: the units stop (a take, a reset) or start (an activation). */
  void StopUnitsLocked();
  void StartUnitsLocked();
  void RouteChangedLocked(IosRouteChangeReason reason);
  void BackgroundMicLocked(bool background);
  IosPortType OutputLocked() const;
  void EndedNowLocked();
  /** R14: a non-mixable activation is refused for priority now. */
  bool PriorityRefusedLocked() const;
  /** R14: the voice-processing unit's start and a separate mic's open fail (block) or work again (unblock). */
  void BlockOpensLocked();
  void UnblockOpensLocked();
  /** R17: the input gate follows the input in use. */
  void UpdateInputGateLocked();

  FaultScript& script_;
  const IosRules rules_;
  std::atomic<MicPermission> record_permission_{MicPermission::Granted};
  mutable std::mutex mu_;
  std::unique_ptr<Model> model_;
  /** The phone's notifications (the main thread's); the session's own work runs on the audio owner's thread. */
  std::unique_ptr<TimedLane> main_;
  /** Last: destroyed first (its destructor quiesces the lane above). */
  std::unique_ptr<IosAudioSession> session_;
};

} // namespace pp::media::media_testing
