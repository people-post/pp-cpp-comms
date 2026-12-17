#include "media/testing/EmulatedIosPhone.h"
#include "media/AudioSession.h"
#include "media/AudioSessionPlatform.h"

#include <future>
#include <memory>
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
      resume_(std::make_unique<TimedLane>()),
      concurrent_(std::make_unique<TimedLane>()),
      background_(std::make_unique<TimedLane>()),
      session_(std::make_unique<IosAudioSession>(*this, options)) {
  model_->s.output = OutputLocked();
  SetAudioSessionPlatformForTest(session_.get());
}

EmulatedIosPhone::~EmulatedIosPhone() {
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
    // Twice in a row: a step on one lane may post to another.
    const auto h = kSettleHorizon;
    quiet = (main_->Idle(h) && resume_->Idle(h) && concurrent_->Idle(h) && background_->Idle(h)) ? quiet + 1 : 0;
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
}

void EmulatedIosPhone::StartUnitsLocked() {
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

void EmulatedIosPhone::TakeEnds() {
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
  std::lock_guard lock(mu_);
  model_->s.mode = mode;
  return {};
}

IosAudioSessionPort::Result EmulatedIosPhone::SetPreferredSampleRate(double) {
  return {};
}

IosAudioSessionPort::Result EmulatedIosPhone::SetPreferredIoBufferDuration(double) {
  return {};
}

IosAudioSessionPort::Result EmulatedIosPhone::SetActive(const bool active) {
  std::lock_guard lock(mu_);
  Snapshot& s = model_->s;
  ++s.set_active_calls;
  if (!active) {
    if (rules_.deactivate_busy_while_voice_unit && script_.Open(FaultDevice::VoicePair) > 0) {
      return Result{false, kIosErrorIsBusy, true}; // R9
    }
    s.active = false;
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
  s.active = true;
  StartUnitsLocked();
  return {};
}

IosAudioSessionPort::Result EmulatedIosPhone::OverrideOutputToSpeaker(const bool speaker) {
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
  auto answer = std::make_shared<std::promise<bool>>();
  std::future<bool> running = answer->get_future();
  resume_->Post(std::chrono::milliseconds(0),
                [this, answer] { answer->set_value(session_->RetryChainRunningOnResumeQueue()); });
  return running.wait_for(std::chrono::seconds(2)) != std::future_status::ready || running.get();
}

void EmulatedIosPhone::ConsoleLog(const std::string& text) {
  std::lock_guard lock(mu_);
  model_->console.push_back(text);
}

int64_t EmulatedIosPhone::UptimeMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - model_->boot).count();
}

void EmulatedIosPhone::PostResume(std::function<void()> fn) {
  resume_->Post(std::chrono::milliseconds(0), std::move(fn));
}

void EmulatedIosPhone::PostResumeAfter(const std::chrono::milliseconds delay, std::function<void()> fn) {
  resume_->Post(delay, std::move(fn));
}

void EmulatedIosPhone::PostAfter(const std::chrono::milliseconds delay, std::function<void()> fn) {
  concurrent_->Post(delay, std::move(fn));
}

void EmulatedIosPhone::PostBackground(std::function<void()> fn) {
  background_->Post(std::chrono::milliseconds(0), std::move(fn));
}

void EmulatedIosPhone::Quiesce() {
  main_->Stop();
  resume_->Stop();
  concurrent_->Stop();
  background_->Stop();
}

} // namespace pp::media::media_testing
