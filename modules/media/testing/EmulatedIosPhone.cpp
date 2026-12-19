#include "media/testing/EmulatedIosPhone.h"
#include "media/SessionInactiveError.h"
#include "media/AudioOwner.h"
#include "media/AudioSession.h"
#include "media/AudioSessionPlatform.h"

#include <future>
#include <memory>
#include <thread>
#include <utility>

namespace pp::media::media_testing {

using Clock = std::chrono::steady_clock;

namespace {
/** Settle waits for steps due within this (a deactivation's busy retries), not for the retry chain's later ticks. */
constexpr std::chrono::milliseconds kSettleHorizon{500};
} // namespace

struct EmulatedIosPhone::Model {
  Snapshot s;
  bool wired = false;
  bool bluetooth = false;
  /** R13: CallKit's activation put the call on the earpiece; an override that takes moves it. */
  bool callkit_earpiece = false;
  IosReports reports;
  /** A take ended while the app was in the background: R11 decides at the return. */
  bool ended_while_background = false;
  /** R4's faults while the app is in the background. */
  std::vector<uint64_t> background_faults;
  /** D9: the system call up now, and when the last one that was not the session's own ended. */
  std::optional<audio_owner::SystemCallKind> system_call;
  std::optional<Clock::time_point> system_call_ended_at;
  /** R14: the system call interrupted the active session (system_call_disturbs_active); its end gives it back. */
  bool system_call_took = false;
  /** R14: the session's activation now was made in a mixable category (the ring's). */
  bool active_mixable = false;
  /** R14's faults while an activation stands refused. */
  std::vector<uint64_t> priority_faults;
  /** R19's faults while the units are stopped with the session (Reports). */
  std::vector<uint64_t> inactive_faults;
  std::vector<std::string> console;
  Clock::time_point boot = Clock::now();
};

namespace {

const char* PortName(const IosPortType port) {
  switch (port) {
    case IosPortType::Receiver:
      return "Receiver";
    case IosPortType::Speaker:
      return "Speaker";
    case IosPortType::Headphones:
      return "Headphones";
    case IosPortType::BluetoothHfp:
      return "BluetoothHFP";
    case IosPortType::BluetoothA2dp:
      return "BluetoothA2DPOutput";
    default:
      return "Other";
  }
}

/** AVAudioSessionInterruptionReason's raw values the model sends. */
std::optional<unsigned long> BeganReason(const IosTaker taker) {
  if (taker == IosTaker::RouteDisconnected) {
    return 4; // route_disconnected
  }
  return 0; // default
}

} // namespace

EmulatedIosPhone::EmulatedIosPhone(FaultScript& script, const IosRules rules, const IosAudioSession::Options options)
    : script_(script),
      rules_(rules),
      model_(std::make_unique<Model>()),
      main_(std::make_unique<TimedLane>()),
      session_(std::make_unique<IosAudioSession>(*this, options)) {
  model_->s.output = OutputLocked();
  SetAudioSessionPlatformForTest(session_.get());
}

EmulatedIosPhone::~EmulatedIosPhone() {
  session_->Close(); // its work on the owner's thread (the lane) runs no more
  SetAudioSessionPlatformForTest(nullptr);
  // The lanes stop first: reset() nulls session_ before the session's destructor quiesces them, and a notification
  // still due on a lane would run on the null session in between.
  Quiesce();
  session_.reset();
  // What the session left in AudioSession's own state (B2's ledger checks it before this, when it cares).
  AudioSession::ClearInterruption();
  AudioSession::ClearRouteChange();
  std::lock_guard lock(mu_);
  for (const uint64_t id : model_->background_faults) {
    script_.Remove(id);
  }
  for (const uint64_t id : model_->inactive_faults) {
    script_.Remove(id);
  }
  UnblockOpensLocked();
  script_.SetInputGate(false);
  script_.StartUnits(UnitDirection::Capture);
  script_.StartUnits(UnitDirection::Playback);
}

EmulatedIosPhone::Snapshot EmulatedIosPhone::Read() const {
  std::lock_guard lock(mu_);
  return model_->s;
}

std::vector<std::string> EmulatedIosPhone::ConsoleLines() const {
  std::lock_guard lock(mu_);
  return model_->console;
}

bool EmulatedIosPhone::Settle(const std::chrono::milliseconds within) {
  const auto deadline = Clock::now() + within;
  int quiet = 0;
  while (Clock::now() < deadline) {
    // Twice in a row: a step on one lane may post to another, or to the audio owner (a notice it publishes).
    const auto h = kSettleHorizon;
    quiet = (main_->Idle(h) && AudioOwner::Instance().Idle()) ? quiet + 1 : 0;
    if (quiet >= 2) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

void EmulatedIosPhone::Notify(const std::chrono::milliseconds delay, std::function<void(IosAudioSession&)> fn) {
  main_->Post(delay, [this, fn = std::move(fn)] { fn(*session_); });
}

void EmulatedIosPhone::StopUnitsLocked() {
  script_.StopUnits(UnitDirection::Capture);
  script_.StopUnits(UnitDirection::Playback);
  // R19: a start while the session is not active reports it (Reports) or starts and gives nothing (NothingFlows: the
  // stopped units above).
  if (rules_.start_inactive == IosStartInactive::Reports && model_->inactive_faults.empty()) {
    static const std::string kError = std::string(kSessionInactiveError) + " ('!pla')";
    for (const FaultDevice device : {FaultDevice::VoicePair, FaultDevice::Mic}) {
      if (const uint64_t id = script_.Inject({device, FaultOp::Open, FaultAction::Fail, 0, {}, kError.c_str()});
          id != 0) {
        model_->inactive_faults.push_back(id);
      }
    }
  }
}

void EmulatedIosPhone::StartUnitsLocked() {
  for (const uint64_t id : model_->inactive_faults) {
    script_.Remove(id);
  }
  model_->inactive_faults.clear();
  script_.StartUnits(UnitDirection::Playback);
  // Capture runs only in a category with input.
  const Snapshot& s = model_->s;
  if (!s.category_set || s.category == Category::PlayAndRecord) {
    script_.StartUnits(UnitDirection::Capture);
  }
}

IosPortType EmulatedIosPhone::OutputLocked() const {
  const Snapshot& s = model_->s;
  if (s.speaker_override && !model_->callkit_earpiece) {
    return IosPortType::Speaker;
  }
  if (!s.category_set || s.category == Category::Playback) {
    if (model_->bluetooth) {
      return IosPortType::BluetoothA2dp;
    }
    return model_->wired ? IosPortType::Headphones : IosPortType::Speaker;
  }
  if (model_->bluetooth && (s.options & kAllowBluetoothHfp) != 0) {
    return IosPortType::BluetoothHfp;
  }
  if (model_->wired) {
    return IosPortType::Headphones;
  }
  if (model_->callkit_earpiece) {
    return IosPortType::Receiver;
  }
  return (s.options & kDefaultToSpeaker) != 0 ? IosPortType::Speaker : IosPortType::Receiver;
}

void EmulatedIosPhone::RouteChangedLocked(const IosRouteChangeReason reason) {
  if (reason != IosRouteChangeReason::Override) {
    model_->s.speaker_override = false; // R12: an override lasts until the next route change
  }
  model_->s.output = OutputLocked();
  // R15: separate devices capturing (no voice-processing unit) lose the mic's signal at an override or a category
  // change, until reopened.
  const bool separate_mic = script_.Open(FaultDevice::Mic) > 0 && script_.Open(FaultDevice::VoicePair) == 0;
  if (separate_mic && rules_.route_mic != IosRouteMic::Works &&
      (reason == IosRouteChangeReason::Override || reason == IosRouteChangeReason::CategoryChange)) {
    ++model_->s.route_mic_silenced;
    switch (rules_.route_mic) {
      case IosRouteMic::Zeros:
        script_.KillOpen(UnitDirection::Capture, StreamDeath::Zeros);
        break;
      case IosRouteMic::NearSilence:
        script_.KillOpen(UnitDirection::Capture, StreamDeath::NearSilence);
        break;
      case IosRouteMic::NoFrames:
        script_.KillOpen(UnitDirection::Capture, StreamDeath::Nothing);
        break;
      case IosRouteMic::Works:
        break;
    }
  }
  UpdateInputGateLocked();
  Notify(std::chrono::milliseconds(0), [reason](IosAudioSession& session) { session.OnRouteChange(reason); });
}

void EmulatedIosPhone::BackgroundMicLocked(const bool background) {
  if (!background) {
    for (const uint64_t id : model_->background_faults) {
      script_.Remove(id);
    }
    model_->background_faults.clear();
    return;
  }
  if (rules_.background_mic == IosBackgroundMic::Works || !model_->background_faults.empty()) {
    return;
  }
  const FaultAction action =
      rules_.background_mic == IosBackgroundMic::Fails ? FaultAction::Fail : FaultAction::Silence;
  for (const FaultDevice device : {FaultDevice::Mic, FaultDevice::VoicePair}) {
    if (const uint64_t id = script_.Inject({device, FaultOp::Open, action}); id != 0) {
      model_->background_faults.push_back(id);
    }
  }
}

void EmulatedIosPhone::UpdateInputGateLocked() {
  const Snapshot& s = model_->s;
  const bool record = !s.category_set || s.category == Category::PlayAndRecord;
  const bool external = model_->wired || (model_->bluetooth && (s.options & kAllowBluetoothHfp) != 0);
  script_.SetInputGate(rules_.external_input_gates && record && external);
}

bool EmulatedIosPhone::PriorityRefusedLocked() const {
  const Model& m = *model_;
  if (m.system_call && *m.system_call != audio_owner::SystemCallKind::CallsOwn) {
    return true;
  }
  if (!m.system_call_ended_at) {
    return false;
  }
  switch (rules_.priority) {
    case IosPriorityRefusal::WhileUp:
      return false;
    case IosPriorityRefusal::AfterEnd:
      return Clock::now() < *m.system_call_ended_at + rules_.priority_after_end;
    case IosPriorityRefusal::WhileMixableActive:
      return m.s.active && m.active_mixable;
  }
  return false;
}

void EmulatedIosPhone::BlockOpensLocked() {
  if (!model_->priority_faults.empty()) {
    return;
  }
  for (const FaultDevice device : {FaultDevice::VoicePair, FaultDevice::Mic}) {
    if (const uint64_t id = script_.Inject({device, FaultOp::Open, FaultAction::Fail}); id != 0) {
      model_->priority_faults.push_back(id);
    }
  }
}

void EmulatedIosPhone::UnblockOpensLocked() {
  for (const uint64_t id : model_->priority_faults) {
    script_.Remove(id);
  }
  model_->priority_faults.clear();
}

void EmulatedIosPhone::EndedNowLocked() {
  switch (rules_.end) {
    case IosEnd::Ended:
      Notify(std::chrono::milliseconds(0), [](IosAudioSession& session) { session.OnInterruptionEnded(); });
      break;
    case IosEnd::Late:
      Notify(rules_.end_late, [](IosAudioSession& session) { session.OnInterruptionEnded(); });
      break;
    case IosEnd::Never:
      break;
  }
}

bool EmulatedIosPhone::TakeBegins(const IosTaker taker) {
  const bool managed = session_->StateForTest().system_managed;
  std::lock_guard lock(mu_);
  Snapshot& s = model_->s;
  if (taker == IosTaker::OtherApp) {
    if (s.app == AppState::Active) {
      return false; // that app is in the background: it cannot interrupt the app in front (R3)
    }
    if (managed && !rules_.callkit_interrupted_by_other_app) {
      return false; // R6: a call's session has phone-call priority
    }
  }
  model_->ended_while_background = false;
  if (taker != IosTaker::RouteDisconnected) {
    s.holder = taker;
  }
  const bool was_active = s.active;
  s.active = false;
  StopUnitsLocked();
  if (was_active) {
    Notify(std::chrono::milliseconds(0),
           [reason = BeganReason(taker)](IosAudioSession& session) { session.OnInterruptionBegan(reason); });
    if (managed && taker == IosTaker::PhoneCall) {
      // CallKit puts the app's call on hold: its session is deactivated (didDeactivateAudioSession).
      Notify(std::chrono::milliseconds(0), [](IosAudioSession& session) { session.NotifySystemActivation(false); });
    }
  }
  return true;
}

void EmulatedIosPhone::TakeEnds(const bool ended) {
  const bool managed = session_->StateForTest().system_managed;
  std::lock_guard lock(mu_);
  Snapshot& s = model_->s;
  if (!s.holder) {
    return;
  }
  const IosTaker taker = *s.holder;
  s.holder.reset();
  if (taker == IosTaker::Assistant) {
    return; // Siri sends no "ended" (R2, Doc)
  }
  if (managed) {
    // CallKit gives the session back after a phone call (didActivate); after another app's take only if R7 says so.
    if (taker == IosTaker::PhoneCall || rules_.callkit_reactivates) {
      s.active = true;
      StartUnitsLocked();
      Notify(std::chrono::milliseconds(0), [](IosAudioSession& session) { session.NotifySystemActivation(true); });
    }
  }
  if (!ended) {
    return;
  }
  if (s.app == AppState::Background && rules_.on_return != IosReturn::EndedInBackground) {
    model_->ended_while_background = true;
    return;
  }
  EndedNowLocked();
}

void EmulatedIosPhone::SetAppState(const AppState state) {
  {
    std::lock_guard lock(mu_);
    Snapshot& s = model_->s;
    s.app = state;
    BackgroundMicLocked(state == AppState::Background);
    if (state == AppState::Active && model_->ended_while_background) {
      model_->ended_while_background = false;
      switch (rules_.on_return) {
        case IosReturn::EndedOnReturn:
          Notify(std::chrono::milliseconds(0), [](IosAudioSession& session) { session.OnInterruptionEnded(); });
          break;
        case IosReturn::Nothing:
          break;
        case IosReturn::SilentlyOurs:
          s.active = true;
          StartUnitsLocked();
          break;
        case IosReturn::EndedInBackground:
          break;
      }
    }
  }
  Notify(std::chrono::milliseconds(0), [state](IosAudioSession& session) { session.OnAppState(state); });
}

void EmulatedIosPhone::PlugWired(const bool plugged) {
  std::lock_guard lock(mu_);
  if (model_->wired == plugged) {
    return;
  }
  model_->wired = plugged;
  RouteChangedLocked(plugged ? IosRouteChangeReason::NewDeviceAvailable : IosRouteChangeReason::OldDeviceUnavailable);
}

void EmulatedIosPhone::ConnectBluetooth(const bool connected) {
  std::lock_guard lock(mu_);
  if (model_->bluetooth == connected) {
    return;
  }
  model_->bluetooth = connected;
  RouteChangedLocked(connected ? IosRouteChangeReason::NewDeviceAvailable : IosRouteChangeReason::OldDeviceUnavailable);
}

void EmulatedIosPhone::ResetMediaServices() {
  std::lock_guard lock(mu_);
  Snapshot& s = model_->s;
  s.active = false;
  model_->active_mixable = false;
  model_->callkit_earpiece = false;
  s.category_set = false;
  s.category = Category::PlayAndRecord;
  s.mode = Mode::Default;
  s.options = 0;
  s.speaker_override = false;
  s.output = OutputLocked();
  StopUnitsLocked();
  Notify(std::chrono::milliseconds(0), [](IosAudioSession& session) { session.OnMediaServicesReset(); });
}

void EmulatedIosPhone::RewriteSession(const IosRewrite rewrite) {
  std::lock_guard lock(mu_);
  Snapshot& s = model_->s;
  switch (rewrite) {
    case IosRewrite::ToPlayback:
      s.category_set = true;
      s.category = Category::Playback;
      s.options = 0;
      script_.StopUnits(UnitDirection::Capture);
      RouteChangedLocked(IosRouteChangeReason::CategoryChange);
      break;
    case IosRewrite::ToSpeaker:
      s.category_set = true;
      s.category = Category::PlayAndRecord;
      s.options = kDefaultToSpeaker;
      RouteChangedLocked(IosRouteChangeReason::CategoryChange);
      break;
    case IosRewrite::Deactivated:
      s.active = false;
      StopUnitsLocked();
      break;
    case IosRewrite::ToEarpiece:
      s.category_set = true;
      s.category = Category::PlayAndRecord;
      s.options = 0;
      RouteChangedLocked(IosRouteChangeReason::CategoryChange);
      break;
  }
}

void EmulatedIosPhone::SystemCallReported(const audio_owner::SystemCallKind kind) {
  const bool managed = session_->StateForTest().system_managed;
  std::lock_guard lock(mu_);
  Model& m = *model_;
  m.system_call = kind;
  Snapshot& s = m.s;
  // R14's variant: a system call during a live call (a second push) takes the active session as a phone call does.
  if (kind == audio_owner::SystemCallKind::CallsOwn || !rules_.system_call_disturbs_active || !s.active ||
      m.active_mixable) {
    return;
  }
  m.system_call_took = true;
  s.active = false;
  StopUnitsLocked();
  Notify(std::chrono::milliseconds(0), [](IosAudioSession& session) { session.OnInterruptionBegan(0); });
  if (managed) {
    Notify(std::chrono::milliseconds(0), [](IosAudioSession& session) { session.NotifySystemActivation(false); });
  }
}

void EmulatedIosPhone::SystemCallEnded() {
  const bool managed = session_->StateForTest().system_managed;
  std::lock_guard lock(mu_);
  Model& m = *model_;
  if (!m.system_call) {
    return;
  }
  if (*m.system_call != audio_owner::SystemCallKind::CallsOwn) {
    m.system_call_ended_at = Clock::now();
  }
  m.system_call.reset();
  if (!m.system_call_took) {
    return;
  }
  m.system_call_took = false;
  if (managed) {
    m.s.active = true; // CallKit gives the session back, as after a phone call
    m.active_mixable = false;
    UnblockOpensLocked();
    StartUnitsLocked();
    Notify(std::chrono::milliseconds(0), [](IosAudioSession& session) { session.NotifySystemActivation(true); });
  }
  EndedNowLocked();
}

void EmulatedIosPhone::SetReports(const IosReports reports) {
  std::lock_guard lock(mu_);
  model_->reports = reports;
}

void EmulatedIosPhone::CallKitActivates() {
  {
    std::lock_guard lock(mu_);
    Snapshot& s = model_->s;
    s.active = true;
    s.holder.reset();
    model_->active_mixable = false;
    UnblockOpensLocked(); // the system gave the session
    StartUnitsLocked();
    if (rules_.callkit_route != IosCallKitRoute::Kept) {
      model_->callkit_earpiece = true;
      if (rules_.callkit_route == IosCallKitRoute::ToEarpiece) {
        s.speaker_override = false;
      }
      const IosPortType before = s.output;
      s.output = OutputLocked();
      if (s.output != before) {
        // Not RouteChangedLocked: ToEarpieceOverrideKept keeps iOS's record of the override.
        Notify(std::chrono::milliseconds(0),
               [](IosAudioSession& session) { session.OnRouteChange(IosRouteChangeReason::RouteConfigurationChange); });
      }
    }
  }
  Notify(std::chrono::milliseconds(0), [](IosAudioSession& session) { session.NotifySystemActivation(true); });
}

void EmulatedIosPhone::CallKitDeactivates() {
  {
    std::lock_guard lock(mu_);
    model_->s.active = false;
    model_->callkit_earpiece = false;
    model_->s.output = OutputLocked();
  }
  Notify(std::chrono::milliseconds(0), [](IosAudioSession& session) { session.NotifySystemActivation(false); });
}

// IosAudioSessionPort.

void EmulatedIosPhone::InstallObservers() {
  AppState app = AppState::Active;
  {
    std::lock_guard lock(mu_);
    app = model_->s.app;
  }
  session_->OnInitialAppState(app, /*protected_data_available=*/true);
}

IosAudioSessionPort::Result EmulatedIosPhone::SetCategory(const Category category, const uint32_t options) {
  AudioOwner::NoteSessionChange("emulated iOS SetCategory"); // the port itself checks the thread too (ao6)
  std::lock_guard lock(mu_);
  Snapshot& s = model_->s;
  const bool changed = !s.category_set || s.category != category || s.options != options;
  ++s.set_category_calls;
  s.category_set = true;
  s.category = category;
  s.options = options;
  if (s.active && category == Category::Playback) {
    script_.StopUnits(UnitDirection::Capture);
  } else if (s.active && category == Category::PlayAndRecord) {
    script_.StartUnits(UnitDirection::Capture);
  }
  if (changed) {
    RouteChangedLocked(IosRouteChangeReason::CategoryChange);
  }
  return {};
}

IosAudioSessionPort::Result EmulatedIosPhone::SetCategoryWithMode(const Category category, const Mode mode,
                                                                  const uint32_t options) {
  Result result = SetCategory(category, options);
  std::lock_guard lock(mu_);
  model_->s.mode = mode;
  return result;
}

IosAudioSessionPort::Result EmulatedIosPhone::SetMode(const Mode mode) {
  AudioOwner::NoteSessionChange("emulated iOS SetMode"); // the port itself checks the thread too (ao6)
  std::lock_guard lock(mu_);
  model_->s.mode = mode;
  return {};
}

IosAudioSessionPort::Result EmulatedIosPhone::SetPreferredSampleRate(double) {
  AudioOwner::NoteSessionChange("emulated iOS SetPreferredSampleRate"); // the port itself checks the thread too (ao6)
  return {};
}

IosAudioSessionPort::Result EmulatedIosPhone::SetPreferredIoBufferDuration(double) {
  AudioOwner::NoteSessionChange(
      "emulated iOS SetPreferredIoBufferDuration"); // the port itself checks the thread too (ao6)
  return {};
}

IosAudioSessionPort::Result EmulatedIosPhone::SetActive(const bool active) {
  AudioOwner::NoteSessionChange("emulated iOS SetActive"); // the port itself checks the thread too (ao6)
  // R18: while the release runs, the devices are being closed with it: a new open fails or waits until it returns.
  struct ReleaseBusy {
    FaultScript& script;
    std::vector<uint64_t> faults;
    ~ReleaseBusy() {
      for (const uint64_t id : faults) {
        script.Remove(id);
      }
    }
  } release_busy{script_, {}};
  if (!active && rules_.release_busy != IosReleaseBusy::Neither) {
    const FaultAction action = rules_.release_busy == IosReleaseBusy::Refuses ? FaultAction::Fail : FaultAction::Hang;
    for (const FaultDevice device : {FaultDevice::Speaker, FaultDevice::Mic, FaultDevice::VoicePair}) {
      if (const uint64_t id = script_.Inject({device, FaultOp::Open, action}); id != 0) {
        release_busy.faults.push_back(id);
      }
    }
  }
  // R16: a slow setActive:NO; reads on other threads wait for it (under the model's lock) or go on.
  const bool slow = !active && rules_.deactivate_delay.count() > 0;
  if (slow && !rules_.reads_wait_for_set_active) {
    std::this_thread::sleep_for(rules_.deactivate_delay);
  }
  std::lock_guard lock(mu_);
  if (slow && rules_.reads_wait_for_set_active) {
    std::this_thread::sleep_for(rules_.deactivate_delay);
  }
  Snapshot& s = model_->s;
  ++s.set_active_calls;
  if (!active) {
    if (rules_.deactivate_busy_while_voice_unit && script_.Open(FaultDevice::VoicePair) > 0) {
      return Result{false, kIosErrorIsBusy, true}; // R9
    }
    s.active = false;
    model_->active_mixable = false;
    model_->callkit_earpiece = false; // the next activation starts from what the app set
    s.output = OutputLocked();
    return {};
  }
  if (s.holder) {
    switch (*s.holder) {
      case IosTaker::OtherApp:
        if (s.app != AppState::Active) {
          return Result{false, kIosErrorCannotInterruptOthers, false}; // R3
        }
        // R1: the app in front takes the audio back; the other app is interrupted.
        s.holder.reset();
        break;
      case IosTaker::PhoneCall:
      case IosTaker::Assistant:
      case IosTaker::Alarm:
      case IosTaker::RouteDisconnected:
        return Result{false, kIosErrorInsufficientPriority, false};
    }
  }
  // R14: a non-mixable activation, unless the session is already active non-mixably (a live call keeps it).
  const bool mixable = s.category_set && (s.options & kMixWithOthers) != 0;
  const bool live = s.active && !model_->active_mixable;
  if (!mixable && !live && PriorityRefusedLocked()) {
    BlockOpensLocked();
    return Result{false, kIosErrorInsufficientPriority, false};
  }
  if (!live) {
    model_->active_mixable = mixable;
  }
  s.active = true;
  UnblockOpensLocked();
  StartUnitsLocked();
  return {};
}

IosAudioSessionPort::Result EmulatedIosPhone::OverrideOutputToSpeaker(const bool speaker) {
  AudioOwner::NoteSessionChange("emulated iOS OverrideOutputToSpeaker"); // the port itself checks the thread too (ao6)
  std::lock_guard lock(mu_);
  Snapshot& s = model_->s;
  if (s.speaker_override == speaker) {
    return {}; // R13's kept override: the same again changes nothing
  }
  s.speaker_override = speaker;
  if (speaker) {
    model_->callkit_earpiece = false;
  }
  const IosPortType before = s.output;
  s.output = OutputLocked();
  if (s.output != before) {
    RouteChangedLocked(IosRouteChangeReason::Override);
  }
  return {};
}

IosAudioSessionPort::Settings EmulatedIosPhone::ReadSettings() {
  std::lock_guard lock(mu_);
  const Snapshot& s = model_->s;
  Settings settings;
  if (s.category_set) {
    settings.category = s.category; // unset: iOS's own default (SoloAmbient), none the logic sets
  }
  settings.mode = s.mode;
  settings.options = s.options;
  const IosReports& reports = model_->reports;
  if (reports.mode_other) {
    settings.mode.reset();
  }
  settings.options = (settings.options & ~reports.options_cleared) | reports.options_added;
  return settings;
}

bool EmulatedIosPhone::OtherAudioPlaying() {
  std::lock_guard lock(mu_);
  return model_->s.holder == IosTaker::OtherApp;
}

bool EmulatedIosPhone::SecondaryAudioShouldBeSilencedHint() {
  return OtherAudioPlaying();
}

IosPortType EmulatedIosPhone::OutputPort() {
  std::lock_guard lock(mu_);
  return model_->s.output;
}

std::string EmulatedIosPhone::OutputsForLog() {
  std::lock_guard lock(mu_);
  const char* name = PortName(model_->s.output);
  return std::string(name) + ":" + name;
}

std::string EmulatedIosPhone::CategoryForLog() {
  std::lock_guard lock(mu_);
  const Snapshot& s = model_->s;
  if (!s.category_set) {
    return "AVAudioSessionCategorySoloAmbient";
  }
  return s.category == Category::PlayAndRecord ? "AVAudioSessionCategoryPlayAndRecord"
                                               : "AVAudioSessionCategoryPlayback";
}

std::string EmulatedIosPhone::ModeForLog() {
  std::lock_guard lock(mu_);
  return model_->s.mode == Mode::VoiceChat ? "AVAudioSessionModeVoiceChat" : "AVAudioSessionModeDefault";
}

unsigned long EmulatedIosPhone::CategoryOptionsForLog() {
  std::lock_guard lock(mu_);
  return model_->s.options;
}

std::string EmulatedIosPhone::RouteDetailsForLog() {
  const std::string category = CategoryForLog();
  const std::string mode = ModeForLog();
  std::lock_guard lock(mu_);
  const Snapshot& s = model_->s;
  return "category=" + category + " mode=" + mode + " options=" + std::to_string(s.options) +
         " output=" + PortName(s.output) + " input=" + (model_->wired ? "HeadsetMic" : "MicrophoneBuiltIn") +
         " other_audio=" + (s.holder == IosTaker::OtherApp ? "1" : "0") + " active=" + (s.active ? "1" : "0");
}

bool EmulatedIosPhone::RetryChainRunning() {
  // The chain lives on the owner's thread (the session's lane): read there, after what is queued before.
  bool running = false;
  const AudioOwner::Lane lane;
  lane.RunAndWait([this, &running] { running = session_->RetryChainRunningOnOwnerThread(); });
  return running;
}

void EmulatedIosPhone::ConsoleLog(const std::string& text) {
  std::lock_guard lock(mu_);
  model_->console.push_back(text);
}

int64_t EmulatedIosPhone::UptimeMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - model_->boot).count();
}

void EmulatedIosPhone::Quiesce() {
  main_->Stop();
}

} // namespace pp::media::media_testing
