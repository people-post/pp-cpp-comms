#include "media/AndroidAudioSession.h"

#include "common/Logger.h"
#include "media/AudioOwner.h"
#include "media/AudioSession.h"

#include <optional>
#include <string>
#include <vector>
#include "media/types/Names.h"

namespace pp::media {

namespace {

/** The app's file log (SDL_Log reaches logcat only): the session's decisions and what the host answered. */
logging::Logger& SessionLog() {
  static logging::Logger log = logging::getLogger("AudioSession");
  return log;
}

const char* RoutedWord(const RoutedSpeaker routed) {
  switch (routed) {
    case RoutedSpeaker::On:
      return "speaker";
    case RoutedSpeaker::Off:
      return "earpiece";
    case RoutedSpeaker::Unknown:
      break;
  }
  return "unknown";
}

bool IsLiveShape(const audio_owner::SessionShape& shape) {
  return shape.category == audio_owner::SessionCategory::PlayAndRecord &&
         shape.mode == audio_owner::SessionMode::VoiceChat;
}

} // namespace

/**
 * Under route_mu_. The host routes (MediaHost::set_speakerphone: the app's activity owns AudioManager); its answer is
 * whether it did.
 */
void AndroidAudioSession::RouteSpeakerLocked(const bool on) {
  const MediaHost host = port_.Host();
  const RoutedSpeaker before = routed_;
  AudioOwner::NoteSessionChange("set_speakerphone");
  const bool took = host.set_speakerphone && host.set_speakerphone(on);
  AudioOwner::Instance().NoteDisturbance();
  if (took) {
    routed_ = on ? RoutedSpeaker::On : RoutedSpeaker::Off;
  }
  // "host_took" is only that the host's call returned: whether the OS routed is in its own log (logcat).
  SessionLog().info << "AudioSession route asked speaker=" << (on ? 1 : 0) << " host_took=" << (took ? 1 : 0)
                    << " routed " << RoutedWord(before) << "->" << RoutedWord(routed_);
}

void AndroidAudioSession::ApplySpeakerphoneLocked(const bool on) {
  std::lock_guard lock(route_mu_);
  RouteSpeakerLocked(on);
}

bool AndroidAudioSession::ApplyVoipModeLocked(const bool active) {
  const MediaHost host = port_.Host();
  AudioOwner::NoteSessionChange("set_call_audio_mode");
  const bool took = host.set_call_audio_mode && host.set_call_audio_mode(active);
  SessionLog().info << "AudioSession call audio mode " << (active ? "on" : "off") << " host_took=" << (took ? 1 : 0);
  AudioOwner::Instance().NoteDisturbance(); // a silence starting now is attributable to it (mic health)
  return took;
}

/** Under focus_mu_: the call's audio mode, communication device and speaker choice, which the other call changed. */
void AndroidAudioSession::RestoreCallRouteLocked() {
  if (!session_active_.load()) {
    return;
  }
  ApplyVoipModeLocked(true);
  ApplySpeakerphoneLocked(speakerphone_.load());
}

/** Under focus_mu_: what `step` does there; true when the interruption is over (notify after the lock). */
bool AndroidAudioSession::TakeFocusStepLocked(const AudioFocusInterruption::Step step) {
  switch (step) {
    case AudioFocusInterruption::Step::Begin:
      SessionLog().info << "AudioSession call audio focus lost: interrupted";
      AudioSession::NotifyInterruptionBegan();
      return false;
    case AudioFocusInterruption::Step::RestoreAndEnd:
      SessionLog().info << "AudioSession call audio focus back: restoring the route, resuming";
      RestoreCallRouteLocked();
      return true;
    case AudioFocusInterruption::Step::None:
      return false;
  }
  return false;
}

/**
 * After a loss of the focus that nothing gave back (for good; or for a while, with no gain, A1): ask for it again, and
 * a grant ends the interruption. `why`: what brought the user back (the app in front, a call control).
 */
void AndroidAudioSession::RetakeFocusIfLost(const char* why) {
  bool ended = false;
  {
    std::lock_guard lock(focus_mu_);
    if (!focus_.WantsRetake(session_active_.load())) {
      return;
    }
    const MediaHost host = port_.Host();
    AudioOwner::NoteSessionChange("retake_call_audio_focus");
    const bool granted = host.retake_call_audio_focus ? host.retake_call_audio_focus().value_or(false) : false;
    SessionLog().info << "AudioSession call audio focus asked again (" << why
                      << "): " << (granted ? "granted" : "not yet");
    ended = TakeFocusStepLocked(focus_.OnRetake(granted, AudioSession::IsInterrupted()));
  }
  if (ended) {
    AudioSession::NotifyInterruptionEnded();
  }
}

bool AndroidAudioSession::QueryHasEarpieceRoute() {
  const int cached = has_earpiece_.load(std::memory_order_acquire);
  if (cached >= 0) {
    return cached != 0;
  }
  const MediaHost host = port_.Host();
  const std::optional<bool> has = host.has_earpiece_route ? host.has_earpiece_route() : std::nullopt;
  if (!has) {
    return true; // fail open: keep toggle until the host can tell (its activity is ready)
  }
  has_earpiece_.store(*has ? 1 : 0, std::memory_order_release);
  return *has;
}

// The audio owner's steps (AR015, ao5), on its thread, in DESIGN's order. The category step of a live session is the
// call's mode and focus (the host asks for both); a reapply (a reopen: an OEM route change can drop the mode) and the
// speaker chosen take it again, as each activation did before. The output step is the communication device: the
// speaker or the earpiece, routed by its rule (SpeakerRouteOnOutputStep). A ring or a clip changes nothing here.

SessionStepResult AndroidAudioSession::SetSessionCategory(const audio_owner::SessionShape& shape) {
  SessionStepResult out;
  out.renew_activation = true; // the activation only marks the live session: the walk always takes it after this
  if (!IsLiveShape(shape)) {
    if (session_active_.load()) {
      EndLiveSession(); // the call left and a ring or a clip stays: no call mode or route under it
    }
    return out;
  }
  out.ok = ApplyVoipModeLocked(true);
  return out;
}

SessionStepResult AndroidAudioSession::ActivateSession(const audio_owner::SessionShape& shape) {
  if (IsLiveShape(shape) && !session_active_.exchange(true)) {
    std::lock_guard lock(route_mu_);
    routed_this_session_ = false; // the session's first output step routes, wherever the route was left
  }
  // The call's audio does not wait for the focus (A3): a grant or a loss arrives as a focus change.
  return {};
}

void AndroidAudioSession::ApplySessionOutput(const AudioSession::AudioOutput output) {
  if (!session_active_.load()) {
    return; // the communication device is the live session's only
  }
  const bool on = output == AudioSession::AudioOutput::Speaker;
  speakerphone_.store(on);
  std::lock_guard lock(route_mu_);
  switch (SpeakerRouteOnOutputStep(routed_this_session_, routed_, on, port_.AnyMicEndpointOpen())) {
    case SpeakerRouteStep::Route:
      RouteSpeakerLocked(on);
      routed_this_session_ = true;
      return;
    case SpeakerRouteStep::Unchanged:
      return;
    case SpeakerRouteStep::AfterTheMic:
      SessionLog().info << "AudioSession route to " << (on ? "speaker" : "earpiece")
                        << " after the mic closed (at the session's end or the next reopen) routed="
                        << RoutedWord(routed_);
      return;
  }
}

void AndroidAudioSession::DeactivateSession() {
  if (!session_active_.load()) {
    return; // a ring or a clip: nothing was set
  }
  EndLiveSession();
}

void AndroidAudioSession::EndLiveSession() {
  std::lock_guard lock(focus_mu_);
  session_active_.store(false);
  speakerphone_.store(false); // the next session's output comes with its own output step
  last_output_.store(static_cast<int>(AudioSession::AudioOutput::Unknown), std::memory_order_relaxed);
  focus_.Reset();
  held_for_phone_call_ = false;
  AudioSession::ClearInterruption();
  ApplySpeakerphoneLocked(false);
  ApplyVoipModeLocked(false);
}

std::vector<AudioSession::AudioOutput> AndroidAudioSession::Outputs() {
  using Output = AudioSession::AudioOutput;
  // A phone has its earpiece and its loudspeaker (a tablet the loudspeaker alone); a headset or a Bluetooth device is
  // listed while the call is heard there (the reconciliation's last read).
  std::vector<Output> outputs;
  if (QueryHasEarpieceRoute()) {
    outputs.push_back(Output::Earpiece);
  }
  outputs.push_back(Output::Speaker);
  const Output now = CurrentOutput();
  if (now == Output::Wired || now == Output::Bluetooth || now == Output::Other) {
    outputs.push_back(now);
  }
  return outputs;
}

AudioSession::AudioOutput AndroidAudioSession::CurrentOutput() {
  if (!session_active_.load()) {
    return AudioSession::AudioOutput::Unknown;
  }
  return static_cast<AudioSession::AudioOutput>(last_output_.load(std::memory_order_relaxed));
}

std::string AndroidAudioSession::RouteStateForLog() {
  std::lock_guard lock(route_mu_);
  return std::string("speaker_wanted=") + (speakerphone_.load() ? "1" : "0") + " routed=" + RoutedWord(routed_) +
         " session_active=" + (session_active_.load() ? "1" : "0");
}

int AndroidAudioSession::CaptureOpenRetryDelayMs(const int attempt_index) {
  constexpr int kRetryDelayMs[] = {0, 80, 200, 400};
  if (attempt_index < 0 || attempt_index >= static_cast<int>(sizeof(kRetryDelayMs) / sizeof(kRetryDelayMs[0]))) {
    return 0;
  }
  return kRetryDelayMs[attempt_index];
}

void AndroidAudioSession::ApplyCaptureAudioHints() {
  // Stock SDL 3.4.16: "Communications" role → AAUDIO_USAGE_VOICE_COMMUNICATION; input preset 7 = VOICE_COMMUNICATION
  // engages the OEM AEC/NS. Speaker-only tablets keep MEDIA usage (paired with MODE_NORMAL in the host's call mode;
  // IN_COMMUNICATION+MEDIA is whisper-quiet).
  const bool communications = SupportsSpeakerToggle();
  SessionLog().info << "AudioSession capture hints " << (communications ? "communications (preset 7)" : "media")
                    << " earpiece_known=" << (has_earpiece_.load() >= 0 ? 1 : 0);
  port_.SetCaptureHints(communications);
}

void AndroidAudioSession::NotifyHostResumed() {
  lane_.Post([this] { RetakeFocusIfLost("app in front"); });
}

void AndroidAudioSession::NotifyHostCallAudioFocus(const int focus_change) {
  AudioOwner::Instance().NoteDisturbance(); // a silence starting now is attributable to it (mic health)
  lane_.Post([this, focus_change] { TakeFocusChange(focus_change); });
}

void AndroidAudioSession::TakeFocusChange(const int focus_change) {
  bool ended = false;
  {
    std::lock_guard lock(focus_mu_);
    const AudioFocusInterruption::Step step = focus_.OnChange(AudioFocusInterruption::FromAndroid(focus_change),
                                                              session_active_.load(), AudioSession::IsInterrupted());
    ended = TakeFocusStepLocked(step);
  }
  if (ended) {
    AudioSession::NotifyInterruptionEnded();
  }
}

namespace {

AudioSession::AudioOutput OutputFor(const HostAudioState::Output output) {
  using Output = AudioSession::AudioOutput;
  switch (output) {
    case HostAudioState::Output::Unknown:
      return Output::Unknown;
    case HostAudioState::Output::Earpiece:
      return Output::Earpiece;
    case HostAudioState::Output::Speaker:
      return Output::Speaker;
    case HostAudioState::Output::Wired:
      return Output::Wired;
    case HostAudioState::Output::Bluetooth:
      return Output::Bluetooth;
    case HostAudioState::Output::Other:
      return Output::Other;
  }
  return Output::Unknown;
}

const char* ModeWord(const HostAudioState::Mode mode) {
  switch (mode) {
    case HostAudioState::Mode::Normal:
      return "normal";
    case HostAudioState::Mode::Ringtone:
      return "ringtone";
    case HostAudioState::Mode::InCall:
      return "in_call";
    case HostAudioState::Mode::InCommunication:
      return "in_communication";
    case HostAudioState::Mode::Other:
      break;
  }
  return "other";
}

} // namespace

void AndroidAudioSession::Reconcile(const int64_t now_ms, std::function<void()> route_repair_due) {
  if (reconcile_queued_.exchange(true, std::memory_order_acq_rel)) {
    return; // the step still queued (the owner is busy) is this one too
  }
  lane_.Post([this, now_ms, due = std::move(route_repair_due)] {
    reconcile_queued_.store(false, std::memory_order_release);
    const bool route_repair = ReconcileOnOwner(now_ms);
    AudioOwner::Instance().NoteChanged(); // what it read back (the output)
    if (route_repair && due) {
      due();
    }
  });
}

void AndroidAudioSession::RepairRoute() {
  lane_.RunAndWait([this] {
    std::lock_guard route_lock(route_mu_);
    RouteSpeakerLocked(speakerphone_.load());
  });
}

/**
 * One step of the reconciliation (AR006), on the owner's thread (posted by the capture thread's tick, which never
 * waits for it): what the host reads back of the phone's audio against what the call wants. Never takes the audio from
 * a phone call that is on; never re-applies what already matches (A7).
 */
bool AndroidAudioSession::ReconcileOnOwner(const int64_t now_ms) {
  const MediaHost host = port_.Host();
  const std::optional<HostAudioState> os = host.read_audio_state ? host.read_audio_state() : std::nullopt;
  if (!os) {
    return false; // the host cannot tell: the notices alone mend, as before
  }
  bool route_repair = false;
  bool begin = false;
  bool end = false;
  {
    std::lock_guard lock(focus_mu_);
    const bool live = session_active_.load();
    if (held_for_phone_call_ && !AudioSession::IsInterrupted()) {
      held_for_phone_call_ = false; // something else ended the hold (a focus gain): it is no longer ours to end
    }
    const bool phone_call = os->mode == HostAudioState::Mode::InCall;
    if (!live) {
      return false;
    }
    last_output_.store(static_cast<int>(OutputFor(os->output)), std::memory_order_relaxed);
    if (phone_call) {
      // The phone's own call has the audio. Told by a focus loss when the call held the focus; otherwise only this
      // read-back says so (G10): hold the call until the phone call is over.
      if (!AudioSession::IsInterrupted()) {
        SessionLog().info << "AudioSession reconcile: a phone call has the audio (no focus loss told it): on hold";
        held_for_phone_call_ = true;
        begin = true;
      }
    } else if (held_for_phone_call_) {
      SessionLog().info << "AudioSession reconcile: the phone call is over: restoring the route, resuming";
      held_for_phone_call_ = false;
      RestoreCallRouteLocked();
      end = true;
    } else if (focus_.WantsRetake(live)) {
      // The take is over when no phone call and no other audio is on: ask for the focus again (A1 "never comes", G4;
      // a loss for good too once nothing plays).
      if (!os->other_audio_playing &&
          focus_lost_.Seen(now_ms, std::string("lost mode=") + ModeWord(os->mode), "ask the focus again")) {
        AudioOwner::NoteSessionChange("retake_call_audio_focus");
        const bool granted = host.retake_call_audio_focus ? host.retake_call_audio_focus().value_or(false) : false;
        SessionLog().info << "AudioSession call audio focus asked again (the take is over): "
                          << (granted ? "granted" : "not yet");
        end = TakeFocusStepLocked(focus_.OnRetake(granted, AudioSession::IsInterrupted()));
      }
    } else {
      focus_lost_.Gone(now_ms);
    }
    // The call's mode, once nothing holds the audio: another app may have reset it to normal (A6, G7). The call's mode
    // is in-communication with an earpiece; a speaker-only device's host keeps normal for the whole call (paired with
    // the media role, ApplyCaptureAudioHints), so normal there is no mismatch. Any other mode is the phone's own
    // (ringing, a call) and is left alone.
    const bool earpiece = QueryHasEarpieceRoute();
    const HostAudioState::Mode call_mode =
        earpiece ? HostAudioState::Mode::InCommunication : HostAudioState::Mode::Normal;
    if (earpiece && !AudioSession::IsInterrupted() && os->mode == HostAudioState::Mode::Normal) {
      if (mode_lost_.Seen(now_ms, std::string("mode ") + ModeWord(os->mode), "set the call's mode")) {
        ApplyVoipModeLocked(true);
      }
    } else if (os->mode == call_mode) {
      mode_lost_.Gone(now_ms);
    }
    // The route, read back (A5: the host's push may have done nothing; another app or the OS may reset it). Only the
    // earpiece against the speaker is the call's to mend: a headset is the person's or the OS's choice (never fought).
    using Output = HostAudioState::Output;
    if (!AudioSession::IsInterrupted() && (os->output == Output::Earpiece || os->output == Output::Speaker)) {
      const bool want_speaker = speakerphone_.load();
      const bool on_speaker = os->output == Output::Speaker;
      const bool wrong = want_speaker ? !on_speaker : (on_speaker && QueryHasEarpieceRoute());
      if (!wrong) {
        route_lost_.Gone(now_ms);
      } else if (route_lost_.Seen(now_ms, on_speaker ? "output speaker" : "output earpiece", "push the call's route")) {
        route_repair = true;
      }
    } else if (os->output == Output::Wired || os->output == Output::Bluetooth) {
      route_lost_.Gone(now_ms);
    }
    AudioSession::PublishReconcileReport(
        ReconcileMismatch::OldestReported(now_ms, {&focus_lost_, &mode_lost_, &route_lost_}));
  }
  if (begin) {
    AudioSession::NotifyInterruptionBegan();
  }
  if (end) {
    AudioSession::NotifyInterruptionEnded();
  }
  return route_repair;
}

void AndroidAudioSession::EndReconcile(const int64_t now_ms) {
  // Behind any reconcile step still queued, so none runs after the end.
  lane_.Post([this, now_ms] {
    std::lock_guard lock(focus_mu_);
    focus_lost_.End(now_ms);
    mode_lost_.End(now_ms);
    route_lost_.End(now_ms);
    AudioSession::PublishReconcileReport(std::nullopt);
  });
}

AndroidAudioSession::State AndroidAudioSession::StateForTest() const {
  State state;
  state.session_active = session_active_.load();
  state.speakerphone = speakerphone_.load();
  {
    std::lock_guard lock(focus_mu_);
    state.focus_lost_for_good = focus_.LostForGood();
  }
  std::lock_guard lock(route_mu_);
  state.routed = routed_;
  return state;
}

} // namespace pp::media
