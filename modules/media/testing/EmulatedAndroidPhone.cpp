#include "media/testing/EmulatedAndroidPhone.h"

#include "media/AudioOwner.h"
#include "media/AudioSession.h"
#include "media/AudioSessionPlatform.h"

#include <thread>
#include <utility>

namespace pp::media::media_testing {

using Clock = std::chrono::steady_clock;

namespace {
/** Settle waits for what is due within this, not for later steps. */
constexpr std::chrono::milliseconds kSettleHorizon{500};
} // namespace

struct EmulatedAndroidPhone::Model {
  Snapshot s;
  /** The call wants the focus (its mode is on): a delayed grant or a gain lands only then. */
  bool focus_wanted = false;
  /** Bumped by every request and abandon: a delayed grant from an older request is dropped. */
  uint64_t focus_gen = 0;
  /** A9's faults while in the background. */
  std::vector<uint64_t> background_faults;
};

EmulatedAndroidPhone::EmulatedAndroidPhone(FaultScript& script, const AndroidRules rules)
    : script_(script),
      rules_(rules),
      model_(std::make_unique<Model>()),
      looper_(std::make_unique<TimedLane>()),
      session_(std::make_unique<AndroidAudioSession>(*this)) {
  model_->s.output = OutputLocked();
  SetAudioSessionPlatformForTest(session_.get());
}

EmulatedAndroidPhone::~EmulatedAndroidPhone() {
  session_->Close(); // its work on the owner's thread (the lane) runs no more
  SetAudioSessionPlatformForTest(nullptr);
  looper_->Stop(); // nothing more reaches the session
  session_.reset();
  AudioSession::ClearInterruption();
  AudioSession::ClearRouteChange();
  std::lock_guard lock(mu_);
  for (const uint64_t id : model_->background_faults) {
    script_.Remove(id);
  }
  script_.StartUnits(UnitDirection::Capture);
  script_.StartUnits(UnitDirection::Playback);
}

EmulatedAndroidPhone::Snapshot EmulatedAndroidPhone::Read() const {
  std::lock_guard lock(mu_);
  return model_->s;
}

bool EmulatedAndroidPhone::Settle(const std::chrono::milliseconds within) {
  const auto deadline = Clock::now() + within;
  int quiet = 0;
  while (Clock::now() < deadline) {
    // Twice in a row: a step on the looper may post to the audio owner (a notice it publishes), and back.
    quiet = (looper_->Idle(kSettleHorizon) && AudioOwner::Instance().Idle()) ? quiet + 1 : 0;
    if (quiet >= 2) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

EmulatedAndroidPhone::Output EmulatedAndroidPhone::OutputLocked() const {
  const Snapshot& s = model_->s;
  if (s.speaker_asked) {
    return Output::Speaker;
  }
  if (s.bluetooth) {
    return Output::Bluetooth;
  }
  if (s.wired) {
    return Output::Wired;
  }
  return rules_.earpiece ? Output::Earpiece : Output::Speaker;
}

void EmulatedAndroidPhone::RouteChangedLocked(const Output before) {
  model_->s.output = OutputLocked();
  if (model_->s.output != before && rules_.route_change_kills) {
    script_.KillOpen(UnitDirection::Capture, *rules_.route_change_kills); // A4
  }
}

void EmulatedAndroidPhone::PostFocusLocked(const int focus_change, const std::chrono::milliseconds delay) {
  looper_->Post(delay, [focus_change] { AudioSession::NotifyHostCallAudioFocus(focus_change); });
}

bool EmulatedAndroidPhone::RequestFocusLocked() {
  Model& m = *model_;
  const AndroidFocusAnswer answer = m.s.focus_requests == 0 ? rules_.focus : rules_.refocus.value_or(rules_.focus);
  ++m.s.focus_requests;
  const uint64_t gen = ++m.focus_gen;
  if (m.s.taker == AndroidTaker::PhoneCall) {
    return false; // AUDIOFOCUS_REQUEST_FAILED during a phone call
  }
  switch (answer) {
    case AndroidFocusAnswer::Granted:
      m.s.focus = true;
      m.s.taker.reset(); // another app's focus is taken back: it gets the loss
      return true;
    case AndroidFocusAnswer::Delayed:
      looper_->Post(rules_.focus_delay, [this, gen] {
        {
          std::lock_guard lock(mu_);
          if (model_->focus_gen != gen || !model_->focus_wanted || model_->s.taker == AndroidTaker::PhoneCall) {
            return;
          }
          model_->s.focus = true;
          model_->s.taker.reset();
        }
        AudioSession::NotifyHostCallAudioFocus(kAndroidFocusGain);
      });
      return false;
    case AndroidFocusAnswer::Refused:
      return false;
  }
  return false;
}

bool EmulatedAndroidPhone::SetCallAudioMode(const bool active) {
  AudioOwner::NoteSessionChange("emulated Android set_call_audio_mode"); // the port itself checks the thread too (ao6)
  std::lock_guard lock(mu_);
  Model& m = *model_;
  ++m.s.mode_sets;
  const Mode before = m.s.mode;
  if (m.s.mode != Mode::InCall) { // the phone call's mode is the phone's while it lasts
    // As a host does: a speaker-only device keeps normal for the call (in-communication with the media role is quiet).
    m.s.mode = active && rules_.earpiece ? Mode::InCommunication : Mode::Normal;
  }
  if (active) {
    m.focus_wanted = true;
    if (!m.s.focus) {
      (void)RequestFocusLocked();
    }
  } else {
    m.focus_wanted = false;
    m.s.focus = false; // abandonAudioFocusRequest
    ++m.focus_gen;
  }
  if (m.s.mode != before && rules_.mode_change_kills) {
    script_.KillOpen(UnitDirection::Capture, *rules_.mode_change_kills); // A8
  }
  return true;
}

bool EmulatedAndroidPhone::SetSpeakerphone(const bool on) {
  AudioOwner::NoteSessionChange("emulated Android set_speakerphone"); // the port itself checks the thread too (ao6)
  std::lock_guard lock(mu_);
  Snapshot& s = model_->s;
  ++s.route_pushes;
  const Output before = OutputLocked();
  const bool same = s.speaker_asked == on;
  s.speaker_asked = on;
  if (same && OutputLocked() == before) {
    if (rules_.repush_kills) {
      script_.KillOpen(UnitDirection::Capture, *rules_.repush_kills); // A7
    }
    return true;
  }
  RouteChangedLocked(before);
  return true;
}

std::optional<bool> EmulatedAndroidPhone::RetakeFocus() {
  AudioOwner::NoteSessionChange(
      "emulated Android retake_call_audio_focus"); // the port itself checks the thread too (ao6)
  std::lock_guard lock(mu_);
  if (!model_->focus_wanted) {
    return false;
  }
  return RequestFocusLocked();
}

/** What AudioManager says now: its mode, and whether another app's audio plays (the taker, while it holds). */
std::optional<HostAudioState> EmulatedAndroidPhone::ReadAudioState() {
  std::lock_guard lock(mu_);
  const Snapshot& s = model_->s;
  HostAudioState state;
  switch (s.mode) {
    case Mode::Normal:
      state.mode = HostAudioState::Mode::Normal;
      break;
    case Mode::InCommunication:
      state.mode = HostAudioState::Mode::InCommunication;
      break;
    case Mode::InCall:
      state.mode = HostAudioState::Mode::InCall;
      break;
  }
  state.other_audio_playing = s.taker == AndroidTaker::OtherApp || s.taker == AndroidTaker::OtherAppForGood;
  switch (OutputLocked()) {
    case Output::Earpiece:
      state.output = HostAudioState::Output::Earpiece;
      break;
    case Output::Speaker:
      state.output = HostAudioState::Output::Speaker;
      break;
    case Output::Wired:
      state.output = HostAudioState::Output::Wired;
      break;
    case Output::Bluetooth:
      state.output = HostAudioState::Output::Bluetooth;
      break;
  }
  return state;
}

MediaHost EmulatedAndroidPhone::Host() {
  MediaHost host;
  host.set_call_audio_mode = [this](const bool active) { return SetCallAudioMode(active); };
  host.set_speakerphone = [this](const bool on) { return SetSpeakerphone(on); };
  host.has_earpiece_route = [this]() -> std::optional<bool> { return rules_.earpiece; };
  host.retake_call_audio_focus = [this] { return RetakeFocus(); };
  if (rules_.host_reads_audio_state) {
    host.read_audio_state = [this] { return ReadAudioState(); };
  }
  return host;
}

void EmulatedAndroidPhone::SetCaptureHints(const bool communications) {
  std::lock_guard lock(mu_);
  model_->s.communications_hints = communications;
}

bool EmulatedAndroidPhone::AnyMicEndpointOpen() {
  return script_.Open(FaultDevice::Mic) > 0;
}

bool EmulatedAndroidPhone::TakeBegins(const AndroidTaker taker) {
  std::lock_guard lock(mu_);
  Snapshot& s = model_->s;
  if (taker == AndroidTaker::PhoneCall) {
    s.taker = taker;
    s.mode = Mode::InCall;
    // The call has the mic and the speaker while it lasts: our streams give and play nothing until reopened after.
    script_.StopUnits(UnitDirection::Capture);
    script_.StopUnits(UnitDirection::Playback);
    if (s.focus) {
      s.focus = false;
      PostFocusLocked(kAndroidFocusLossTransient);
    }
    return true;
  }
  if (!s.focus) {
    return false;
  }
  s.focus = false;
  s.taker = taker;
  PostFocusLocked(taker == AndroidTaker::OtherAppForGood ? kAndroidFocusLoss : kAndroidFocusLossTransient);
  return true;
}

void EmulatedAndroidPhone::TakeEnds() {
  std::lock_guard lock(mu_);
  Model& m = *model_;
  if (!m.s.taker) {
    return;
  }
  const AndroidTaker taker = *m.s.taker;
  if (taker == AndroidTaker::OtherAppForGood) {
    return; // A2: the other app keeps the focus it took for good; no gain comes
  }
  m.s.taker.reset();
  if (taker == AndroidTaker::PhoneCall) {
    m.s.mode = Mode::Normal; // the host puts the call's mode back when its focus comes back
    script_.StartUnits(UnitDirection::Capture);
    script_.StartUnits(UnitDirection::Playback);
  }
  if (rules_.gain == AndroidGain::Never || !m.focus_wanted) {
    return;
  }
  const uint64_t gen = m.focus_gen;
  looper_->Post(rules_.gain_delay, [this, gen] {
    {
      std::lock_guard lock(mu_);
      if (model_->focus_gen != gen || !model_->focus_wanted || model_->s.taker || model_->s.focus) {
        return;
      }
      model_->s.focus = true;
    }
    AudioSession::NotifyHostCallAudioFocus(kAndroidFocusGain); // A1
  });
}

void EmulatedAndroidPhone::BackgroundMicLocked(const bool background) {
  Model& m = *model_;
  if (!background) {
    for (const uint64_t id : m.background_faults) {
      script_.Remove(id);
    }
    m.background_faults.clear();
    return;
  }
  if (rules_.mic_foreground_service || !m.background_faults.empty()) {
    return;
  }
  // A9: no microphone foreground service: the mic open now and every one opened in the background.
  if (rules_.background_mic == AndroidBackgroundMic::Zeros) {
    script_.KillOpen(UnitDirection::Capture, StreamDeath::Zeros);
    m.background_faults.push_back(script_.Inject(Fault{FaultDevice::Mic, FaultOp::Open, FaultAction::Silence}));
  } else {
    script_.KillOpen(UnitDirection::Capture, StreamDeath::Error);
    m.background_faults.push_back(script_.Inject(Fault{FaultDevice::Mic, FaultOp::Open, FaultAction::Fail}));
  }
}

void EmulatedAndroidPhone::SetAppState(const AppState state) {
  {
    std::lock_guard lock(mu_);
    model_->s.app = state;
    BackgroundMicLocked(state == AppState::Background);
  }
  if (state == AppState::Foreground) {
    looper_->Post(std::chrono::milliseconds(0), [] { AudioSession::NotifyHostResumed(); }); // the activity's onResume
  }
}

void EmulatedAndroidPhone::PlugWired(const bool plugged) {
  std::lock_guard lock(mu_);
  const Output before = OutputLocked();
  model_->s.wired = plugged;
  RouteChangedLocked(before);
}

void EmulatedAndroidPhone::ConnectBluetooth(const bool connected) {
  std::lock_guard lock(mu_);
  const Output before = OutputLocked();
  model_->s.bluetooth = connected;
  RouteChangedLocked(before);
}

void EmulatedAndroidPhone::OtherClearsRoute() {
  std::lock_guard lock(mu_);
  const Output before = OutputLocked();
  model_->s.speaker_asked = false; // the communication device cleared: the call is heard where the phone puts it
  RouteChangedLocked(before);
}

void EmulatedAndroidPhone::OtherSetsModeNormal() {
  std::lock_guard lock(mu_);
  Snapshot& s = model_->s;
  if (s.mode != Mode::InCommunication) {
    return;
  }
  s.mode = Mode::Normal; // A6
  if (rules_.mode_change_kills) {
    script_.KillOpen(UnitDirection::Capture, *rules_.mode_change_kills);
  }
}

} // namespace pp::media::media_testing
