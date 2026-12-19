#include "media/IosAudioSession.h"

#include "common/Logger.h"
#include "common/Utilities.h"
#include "common/Metrics.h"
#include "media/AudioOwner.h"
#include "media/AudioSession.h"

#include <cstring>
#include <string>
#include <thread>
#include "media/types/Names.h"

namespace pp::media {

namespace {

/**
 * What the audio owner publishes may have changed once this returns (an OS notice handled, a route applied, a release
 * tried): it publishes again on its thread (AudioOwner::NoteChanged, never waits).
 */
struct NoteChangedOnReturn {
  NoteChangedOnReturn() = default;
  NoteChangedOnReturn(const NoteChangedOnReturn&) = delete;
  NoteChangedOnReturn& operator=(const NoteChangedOnReturn&) = delete;
  ~NoteChangedOnReturn() { AudioOwner::Instance().NoteChanged(); }
};

#if defined(PP_DEV_RESUME_RETRY_ONLY) && PP_DEV_RESUME_RETRY_ONLY
/**
 * Local dev builds only (-DPP_DEV_RESUME_RETRY_ONLY=1; CI and TestFlight never define it): the "interruption ended" and
 * app-became-active resumes only log, so the retry chain is tested alone.
 */
constexpr bool kRetryOnly = true;
#else
constexpr bool kRetryOnly = false;
#endif

constexpr int kDeactivateRetries = 5;
constexpr std::chrono::milliseconds kDeactivateRetry{150};
/** AVAudioSessionErrorCodeInsufficientPriority ('!pri'): another session outranks ours now (R14). */
constexpr long kInsufficientPriority = 561017449;
/** Letting our own mixable activation go: a busy setActive:NO is retried this many times, this far apart (R9's). */
constexpr int kLetGoTries = 3;
constexpr std::chrono::milliseconds kLetGoRetry{150};

using Clock = std::chrono::steady_clock;
using TryResult = ResumeRetryChain::TryResult;
using Port = IosAudioSessionPort;

/** The app's file log (NSLog does not reach it). */
logging::Logger& SessionLog() {
  static logging::Logger log = logging::getLogger("AudioSession");
  return log;
}

/**
 * AVAudioSessionInterruptionReasonKey; raw values: 1 and 4 are deprecated / newer than the deployment target. The
 * missing reason too, by a plain return: the MSVC build crashed on a conditional mixing this call with a literal.
 */
logging::ShareWord InterruptionReasonWord(const std::optional<unsigned long> reason) {
  if (!reason) {
    return "none";
  }
  switch (*reason) {
    case 0:
      return "default";
    case 1:
      return "app_was_suspended";
    case 2:
      return "built_in_mic_muted";
    case 4:
      return "route_disconnected"; // iOS 17+: no "ended" follows
    default:
      return "other";
  }
}

logging::ShareWord RouteChangeReasonWord(const IosRouteChangeReason reason) {
  switch (reason) {
    case IosRouteChangeReason::NewDeviceAvailable:
      return "NewDeviceAvailable";
    case IosRouteChangeReason::OldDeviceUnavailable:
      return "OldDeviceUnavailable";
    case IosRouteChangeReason::CategoryChange:
      return "CategoryChange";
    case IosRouteChangeReason::Override:
      return "Override";
    case IosRouteChangeReason::WakeFromSleep:
      return "WakeFromSleep";
    case IosRouteChangeReason::NoSuitableRouteForCategory:
      return "NoSuitableRouteForCategory";
    case IosRouteChangeReason::RouteConfigurationChange:
      return "RouteConfigurationChange";
    case IosRouteChangeReason::Unknown:
      break;
  }
  return "Unknown";
}

/**
 * VoiceChat on both routes: the voice-processing unit (echo cancellation) is only tuned for
 * VoiceChat/VideoChat. The loudspeaker is still reached via DefaultToSpeaker + port override; its
 * volume is made up by the engine's gain on the voice-processing path.
 */
Port::Mode ModeForRoute(bool /*speaker_on*/) {
  return Port::Mode::VoiceChat;
}

/** The live session's category options for the speaker choice. */
uint32_t VoipOptions(const bool speaker_on) {
  uint32_t options = Port::kAllowBluetoothHfp | Port::kAllowBluetoothA2dp;
  if (speaker_on) {
    options |= Port::kDefaultToSpeaker;
  }
  return options;
}

/** The settings as one log word set: `category=… mode=… speaker=… bluetooth=…`. */
std::string SettingsText(const Port::Settings& settings) {
  std::string text = "category=";
  if (!settings.category) {
    text += "other";
  } else {
    text += *settings.category == Port::Category::PlayAndRecord ? "play_and_record" : "playback";
  }
  text += " mode=";
  if (!settings.mode) {
    text += "other";
  } else {
    text += *settings.mode == Port::Mode::VoiceChat ? "voice_chat" : "default";
  }
  text += std::string(" speaker=") + ((settings.options & Port::kDefaultToSpeaker) != 0 ? "1" : "0");
  text += std::string(" bluetooth=") + ((settings.options & Port::kAllowBluetoothHfp) != 0 ? "1" : "0");
  return text;
}

const char* ResultWord(const TryResult result) {
  switch (result) {
    case TryResult::Ok:
      return "ok";
    case TryResult::Failed:
      return "failed";
    case TryResult::Stale:
      return "stale";
    case TryResult::Gone:
      return "gone";
    case TryResult::Already:
      return "already";
  }
  return "other";
}

/** "ok", or "failed(<NSError code>)" for the log. */
std::string OutcomeText(const Port::Result& result) {
  return result.ok ? "ok" : "failed(" + std::to_string(result.code) + ")";
}

} // namespace

/** One TryResume, for its log line. */
struct IosAudioSession::ResumeAttempt {
  TryResult result = TryResult::Gone;
  /** setActive:YES ran (else nothing was there to resume). */
  bool tried = false;
  bool active_ok = false;
  long error_code = 0;
  bool other_audio = false;
  bool silence_hint = false;
  uint64_t gen = 0;
  AppState app = AppState::Unknown;
  /** Under CallKit, the session taken back by us: CallKit had not given it back once the take was over (AR007). */
  bool without_callkit = false;
};

logging::ShareWord IosAudioSession::ByWord(const ResumeBy by) {
  switch (by) {
    case ResumeBy::Retry:
      return "retry";
    case ResumeBy::Ended:
      return "ended";
    case ResumeBy::Foreground:
      return "foreground";
    case ResumeBy::Route:
      return "route";
    case ResumeBy::Reset:
      return "reset";
    case ResumeBy::Priority:
      return "priority";
  }
  return "other";
}

logging::ShareWord IosAudioSession::PortWord(const IosPortType port) {
  switch (port) {
    case IosPortType::None:
      return "none";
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
    case IosPortType::BluetoothLe:
      return "BluetoothLE";
    case IosPortType::UsbAudio:
      return "USBAudio";
    case IosPortType::LineOut:
      return "LineOut";
    case IosPortType::Hdmi:
      return "HDMI";
    case IosPortType::AirPlay:
      return "AirPlay";
    case IosPortType::CarAudio:
      return "CarAudio";
    case IosPortType::BuiltInMic:
      return "BuiltInMic";
    case IosPortType::HeadsetMic:
      return "HeadsetMic";
    case IosPortType::Other:
      break;
  }
  return "other";
}

IosAudioSession::IosAudioSession(IosAudioSessionPort& port, const Options options) : port_(port), options_(options) {}

IosAudioSession::~IosAudioSession() {
  port_.Quiesce();
}

void IosAudioSession::InstallObserversOnce() {
  std::call_once(observers_once_, [this] { port_.InstallObservers(); });
}

/**
 * An interruption of the session activated as `gen` began at `began_at`: on the resume queue, so it is ordered with
 * the resume attempts (an attempt that is between its setActive:YES and its NotifyInterruptionEnded finishes first,
 * then this marks the session interrupted again — never the other way round, which would lose it), mark it
 * interrupted and start the retry chain. Dropped when the call ended or a newer activation took the session by then.
 */
void IosAudioSession::PostInterruptionBegan(const Clock::time_point began_at, const uint64_t gen) {
  port_.PostResume([this, began_at, gen] {
    if (!session_active_.load() || session_gen_.load() != gen) {
      return;
    }
    AudioSession::NotifyInterruptionBegan();
    BeginRetryChain(began_at);
  });
}

void IosAudioSession::PostResume(const ResumeBy by, const bool reapply) {
  port_.PostResume([this, by, reapply] { RunResume(by, reapply); });
}

/**
 * The device the session was using went away while the OS had the session: iOS sends no "ended" for that
 * (route_disconnected), and the app stays in the foreground, so nothing else resumes — retry shortly, and once more.
 * A resume only happens when the session can be had (a phone call keeps it), tried with setActive. On the resume
 * queue: the second try sees the first's resume.
 */
void IosAudioSession::ResumeSoonIfSessionFree() {
  for (const int64_t ms : {300, 1000}) {
    port_.PostResumeAfter(std::chrono::milliseconds(ms), [this] { RunResume(ResumeBy::Route, /*reapply=*/false); });
  }
}

// The notifications. An interruption that begins marks the session interrupted (NotifyInterruptionBegan) and starts the
// retry chain (iOS does not always send an end: Siri sends none); its end, a media-services reset, the app becoming
// active again, or the chain's next try resume the session (TryResume, on the resume queue) and run every AudioSession
// interruption handler (AudioSessionInterruptions.cpp). The app's state is kept for the chain.

void IosAudioSession::OnInterruptionEnded() {
  const NoteChangedOnReturn note;
  if (kRetryOnly) {
    SessionLog().info << "AudioSession interruption ended: ignored (retry only)";
  } else {
    PostResume(ResumeBy::Ended, /*reapply=*/false);
  }
}

void IosAudioSession::OnInterruptionBegan(const std::optional<unsigned long> reason) {
  const NoteChangedOnReturn note;
  const auto began_at = Clock::now();
  {
    // The OS has deactivated the session: CallKit's earlier didActivate no longer holds, whether or not a
    // didDeactivate follows (none does after another app's take, R7). Only a new activation gives it back. So also
    // before the call's audio marked the session in use: its start would otherwise take CallKit's activation as
    // holding, set nothing active itself, and start on a session another app has (a dead mic for the whole call).
    std::lock_guard<std::mutex> lock(session_mu_);
    system_active_ = false;
    if (system_managed_) {
      system_revoked_ = true;
    }
  }
  system_cv_.notify_all();
  if (!session_active_.load()) {
    // Maybe ActivateForVoip is between its setActive:YES and marking the session in use: leave a note for it. Look
    // again afterwards, in case it marked the session in use meanwhile.
    began_before_marked_.store(true);
    if (!session_active_.load()) {
      return;
    }
  }
  const logging::ShareWord reason_word = InterruptionReasonWord(reason);
  SessionLog().info << "AudioSession interruption began reason=" << reason_word.view();
  PostInterruptionBegan(began_at, session_gen_.load());
  if (reason && *reason == 4) { // route_disconnected
    ResumeSoonIfSessionFree();
  }
}

void IosAudioSession::OnRouteChange(const IosRouteChangeReason reason) {
  const NoteChangedOnReturn note;
  AudioOwner::Instance().NoteDisturbance(); // a silence starting now is attributable to it (mic health)
  const bool call = session_active_.load();
  if (!call && !voice_playback_.load()) {
    return; // a call's route, or a voice message being played
  }
  if (call && (reason == IosRouteChangeReason::NewDeviceAvailable ||
               reason == IosRouteChangeReason::OldDeviceUnavailable || reason == IosRouteChangeReason::Override)) {
    AudioSession::NoteRouteChanged(); // a device came or went: the call's quality holds for a moment
  }
  const logging::ShareWord reason_word = RouteChangeReasonWord(reason);
  const logging::ShareWord output = PortWord(port_.OutputPort());
  // The call's choice beside what the OS has now (its category too: another holder may have rewritten it), so a route
  // that is not the choice shows in one line.
  SessionLog().info << "AudioSession route change reason=" << reason_word.view() << " output=" << output.view()
                    << " interrupted=" << (AudioSession::IsInterrupted() ? 1 : 0)
                    << " use=" << (call ? "call" : "voice_playback") << " outputs=" << port_.OutputsForLog()
                    << " speaker_flag=" << (speakerphone_.load() ? 1 : 0) << " category=" << port_.CategoryForLog()
                    << " options=" << port_.CategoryOptionsForLog();
  logging::MetricsLine("audio.route")
      .Add("reason", reason_word)
      .Add("output", output)
      .Add("use", call ? logging::ShareWord("call") : logging::ShareWord("voice_playback"))
      .Emit();
  if (call && reason == IosRouteChangeReason::OldDeviceUnavailable && AudioSession::IsInterrupted()) {
    ResumeSoonIfSessionFree();
  }
  if (call && reason == IosRouteChangeReason::CategoryChange) {
    // Maybe someone else in the process rewrote the call's session (D8): look now, not at the next tick.
    port_.PostResume([this] { ReconcileSettings(util::MonotonicNowMs()); });
  }
}

void IosAudioSession::OnAppState(const AppState state) {
  const NoteChangedOnReturn note;
  app_state_.store(state);
  if (state != AppState::Active) {
    return;
  }
  if (!AudioSession::IsInterrupted()) {
    if (session_active_.load()) {
      LogRoute("app active"); // back in a call that saw no interruption: what the OS has now
    }
    return;
  }
  if (kRetryOnly) {
    SessionLog().info << "AudioSession app active: ignored (retry only)";
  } else {
    PostResume(ResumeBy::Foreground, /*reapply=*/false);
  }
}

void IosAudioSession::OnProtectedData(const bool available) {
  protected_data_.store(available ? 1 : 0);
}

void IosAudioSession::OnMediaServicesReset() {
  const NoteChangedOnReturn note;
  PostResume(ResumeBy::Reset, /*reapply=*/true);
}

void IosAudioSession::OnInitialAppState(const AppState state, const bool protected_data_available) {
  // The first live session starts long after launch (and off the main thread): no DidBecomeActive is coming, so the
  // state is read once. A notification seen first wins: this only replaces Unknown.
  AppState expected = AppState::Unknown;
  app_state_.compare_exchange_strong(expected, state);
  int unseen = -1;
  protected_data_.compare_exchange_strong(unseen, protected_data_available ? 1 : 0);
}

/**
 * Diagnostic: what iOS actually ended up with (category / mode / options / output port), the microphone in use (port
 * type, which of the phone's microphones) and the I/O it runs at.
 */
void IosAudioSession::LogRoute(const char* where) {
  SessionLog().info << "AudioSession " << where << ": speaker_flag=" << (speakerphone_.load() ? 1 : 0) << " "
                    << port_.RouteDetailsForLog();
}

/** A ConfigureVoipSession step that failed: its error code (the session goes on as before). */
void IosAudioSession::LogConfigureFailure(const char* what, const Port::Result& result) {
  SessionLog().warning << "AudioSession configure: " << what << " failed code=" << result.code;
}

void IosAudioSession::ApplyRoute(const bool speaker_on) {
  const NoteChangedOnReturn note;
  if (speaker_on && port_.OutputPort() == IosPortType::Receiver) {
    // On the earpiece with Speaker chosen: iOS may still count an earlier speaker override as set (CallKit's late
    // activation moved the call, R13), and the same override again would change nothing. Cleared first, it takes.
    (void)port_.OverrideOutputToSpeaker(false);
  }
  const Port::Result result = port_.OverrideOutputToSpeaker(speaker_on);
  if (!result.ok) {
    // Not taken: the output stays what the category gives (an earpiece choice may come out of the loudspeaker).
    SessionLog().warning << "AudioSession route override failed speaker=" << (speaker_on ? 1 : 0)
                         << " code=" << result.code;
  }
}

/**
 * The live session's category, mode and preferred format. A failure is logged with its code and otherwise ignored, as
 * before: setActive is what counts.
 */
void IosAudioSession::ConfigureVoipSession() {
  Port::Result result = port_.SetCategory(Port::Category::PlayAndRecord, VoipOptions(speakerphone_.load()));
  if (!result.ok) {
    LogConfigureFailure("setCategory", result);
  }
  result = port_.SetMode(ModeForRoute(speakerphone_.load()));
  if (!result.ok) {
    LogConfigureFailure("setMode", result);
  }
  // 48 kHz / 20 ms like the engine: fewer resampling steps and smaller voice-processing chunks.
  result = port_.SetPreferredSampleRate(48000);
  if (!result.ok) {
    LogConfigureFailure("setPreferredSampleRate", result);
  }
  result = port_.SetPreferredIoBufferDuration(0.02);
  if (!result.ok) {
    LogConfigureFailure("setPreferredIOBufferDuration", result);
  }
}

/**
 * Device closes are queued on the media device thread, so setActive:NO can land while the
 * voice-processing unit is still running and fail with IsBusy. Retry a few times, unless a newer
 * call (or ringback) activated the session meanwhile — then that one owns it.
 */
void IosAudioSession::DeactivateAttempt(const uint64_t gen, const int attempts_left) {
  const NoteChangedOnReturn note;
  Port::Result result;
  {
    std::lock_guard<std::mutex> lock(session_mu_);
    if (session_gen_.load() != gen || session_active_.load() || system_managed_) {
      return; // CallKit deactivates the session of a call it owns
    }
    result = port_.SetActive(false);
    if (result.ok) {
      return;
    }
  }
  if (result.busy && attempts_left > 0) {
    port_.ConsoleLog("AudioSession Deactivate: IsBusy, retrying (" + std::to_string(attempts_left) + " left)");
    port_.PostAfter(kDeactivateRetry, [this, gen, attempts_left] { DeactivateAttempt(gen, attempts_left - 1); });
    return;
  }
  port_.ConsoleLog("AudioSession Deactivate: setActive:NO failed: code=" + std::to_string(result.code));
}

void IosAudioSession::ActivateForVoip() {
  InstallObserversOnce();
  ConfigureVoipSession();
  (void)ActivateLive();
  ApplyRoute(speakerphone_.load());
  LogRoute("ActivateForVoip");
}

/**
 * The live session's activation (its settings set before): CallKit's activation waited for at the call's start, then
 * setActive:YES. A failure, or an interruption that came before the session was marked in use, starts the call held
 * (the retry chain). The result is setActive's.
 */
IosAudioSessionPort::Result IosAudioSession::ActivateLive() {
  Port::Result active;
  uint64_t gen = 0;
  bool managed = false;
  bool activated_before = false; // CallKit's didActivate came before this call (no wait)
  bool timed_out = false;
  int64_t waited_ms = 0;
  bool session_starts = false; // the first activation since the session was last released: a call's audio starts
  {
    std::unique_lock<std::mutex> lock(session_mu_);
    // A new generation when the call's session starts; a reopen within the call (every voice-processing open activates
    // again) keeps it, so an interruption or a resume still queued for this call is not taken for another session's.
    gen = session_active_.load() ? session_gen_.load() : session_gen_.fetch_add(1) + 1;
    began_before_marked_.store(false);
    managed = system_managed_;
    if (system_managed_) {
      activated_before = system_active_;
      const auto wait_from = Clock::now();
      // Activating before CallKit's didActivateAudioSession fights its own activation: at the call's start, wait for
      // it. Later in the call (a reopen) CallKit's activation is not waited for: after an interruption it may never
      // come (AR007), and the resume took the session back itself. Nor at the start once an interruption ended
      // CallKit's activation: none follows it (R7); the call activates the session itself, and starts interrupted
      // if the other holder still has it.
      if (!session_active_.load()) {
        system_cv_.wait_for(lock, options_.system_activation_wait,
                            [this] { return system_active_ || !system_managed_ || system_revoked_; });
      }
      waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - wait_from).count();
      if (system_active_) {
        active = Port::Result{};
      } else {
        timed_out = !session_active_.load();
        active = port_.SetActive(true);
      }
    } else {
      active = port_.SetActive(true);
    }
    session_starts = !session_active_.exchange(true);
    // The call has the session: a voice message that was playing was cut off without ReleaseVoice (a call holds the
    // devices then), and its flag would label every later route change as voice playback.
    voice_playback_.store(false);
  }
  if (!active.ok) {
    SessionLog().warning << "AudioSession ActivateForVoip: setActive failed code=" << active.code
                         << " interrupted=" << (AudioSession::IsInterrupted() ? 1 : 0);
  }
  if (active.ok) {
    // The live session subsumes a short holder's (the ring's, a clip's): it is not mixable any more.
    ring_active_.store(false);
    voice_active_.store(false);
    mixable_active_.store(false);
  }
  // The OS holds the session already (Siri, a phone call, another app: no "began" will come, it happened before the
  // session was marked in use), or took it between setActive:YES and the mark: either way the call starts interrupted.
  // A refusal for priority too: held while the owner repairs it and retries.
  if (!active.ok || began_before_marked_.exchange(false)) {
    PostInterruptionBegan(Clock::now(), gen);
  }
  if (session_starts) {
    // How this call's audio began: on the phone's call screen (CallKit owns the session: answered or placed there) or
    // in the app, and the app's state then. locked: protected data unavailable (a passcode-locked phone).
    const int protected_data = protected_data_.load();
    SessionLog().info << "AudioSession call audio starts: via=" << (managed ? "system_ui" : "app")
                      << " app=" << ResumeRetryChain::Word(app_state_.load())
                      << " locked=" << (protected_data < 0 ? "unknown" : (protected_data == 0 ? "1" : "0"));
  }
  if (managed) {
    SessionLog().info << "AudioSession ActivateForVoip: system_managed=1 activated_before="
                      << (activated_before ? 1 : 0) << " waited_ms=" << waited_ms
                      << " timed_out=" << (timed_out ? 1 : 0);
  }
  return active;
}

void IosAudioSession::Deactivate() {
  session_active_.store(false);
  if (AudioSession::IsInterrupted()) {
    // The call ended while the OS still had its audio: nothing gave it back.
    SessionLog().info << "AudioSession Deactivate: still interrupted";
    logging::MetricsLine("call.audio_resume").Add("result", "ended_interrupted").Emit();
  }
  AudioSession::ClearInterruption();
  port_.PostResume([this] { chain_.ClearBegan(); });
  (void)port_.OverrideOutputToSpeaker(false);
  DeactivateAttempt(session_gen_.load(), kDeactivateRetries);
}

void IosAudioSession::CancelPendingDeactivate() {
  std::lock_guard<std::mutex> lock(session_mu_);
  session_gen_.fetch_add(1);
}

void IosAudioSession::SetSystemManaged(const bool managed) {
  {
    std::lock_guard<std::mutex> lock(session_mu_);
    system_managed_ = managed;
    system_revoked_ = false;
    if (!managed) {
      system_active_ = false; // a stale "active" would skip the next setActive:YES
    }
  }
  system_cv_.notify_all();
}

void IosAudioSession::NotifySystemActivation(const bool active) {
  const NoteChangedOnReturn note;
  {
    std::lock_guard<std::mutex> lock(session_mu_);
    system_active_ = active;
    if (active) {
      system_revoked_ = false;
    }
  }
  system_cv_.notify_all();
}

void IosAudioSession::LogAttempt(const ResumeBy by, const ResumeAttempt& attempt, const int failures) {
  const std::string failures_text = failures > 0 ? " failures=" + std::to_string(failures) : std::string();
  SessionLog().info << "AudioSession resume by=" << ByWord(by).view() << " gen=" << attempt.gen
                    << " app=" << ResumeRetryChain::Word(attempt.app)
                    << " set_active=" << (attempt.active_ok ? "ok" : "failed") << " code=" << attempt.error_code
                    << " other_audio=" << (attempt.other_audio ? 1 : 0)
                    << " silence_hint=" << (attempt.silence_hint ? 1 : 0) << " result=" << ResultWord(attempt.result)
                    << (attempt.without_callkit ? " without_callkit=1" : "") << failures_text;
}

/**
 * One try to take the live session back after the OS interrupted it (the OS also stopped the audio units), then let
 * media reopen (NotifyInterruptionEnded). On the resume queue only. Takes no lock and does not call ActivateForVoip (its
 * flag write and gen bump could re-mark an ended call's session as live). `reapply` (a media-services reset: the
 * session's settings are gone, and it needs the reopen whether or not an interruption was seen) sets the category and
 * mode again and skips the "still interrupted?" checks. Every attempt sets the category, mode, preferred sample rate and
 * IO buffer again before setActive:YES (as ActivateForVoip did before the queue): the OS may have reset them. Not under
 * session_mu_ (SetSpeakerphoneOn does the same without it).
 *
 * Invariant: once Deactivate has returned, no path leaves the session active. Deactivate clears session_active_ before
 * its setActive:NO (DeactivateAttempt), and this checks the flag after its own setActive:YES — before the gen, because a
 * newer activation followed by a hang-up changes the gen too. Still set: Deactivate's setActive:NO comes after this
 * setActive:YES (it cannot have started yet), so it wins. Already clear: this undoes its own activation
 * (DeactivateAttempt, which stands back if anything activated since — that one owns the session now). A voice clip that
 * took the session after the hang-up is left alone: its ReleaseVoice ends it. The undo uses the gen read at the START of
 * the attempt (Deactivate does not bump it; every newer activation does, under the lock), so an activation between our
 * setActive:YES and the undo makes DeactivateAttempt stand down. Nothing waits on this queue, and no path takes
 * session_mu_ twice, so none of this can deadlock.
 *
 * Every setActive:YES result is logged here, except a retry's failure: the chain logs those (1st, then every 10th).
 */
IosAudioSession::ResumeAttempt IosAudioSession::TryResume(const ResumeBy by, const bool reapply) {
  ResumeAttempt attempt;
  attempt.gen = session_gen_.load();
  attempt.app = app_state_.load();
  if (!session_active_.load() || (!reapply && !AudioSession::IsInterrupted())) {
    attempt.result = TryResult::Gone;
    return attempt;
  }
  ConfigureVoipSession();
  attempt.tried = true;
  bool managed = false;
  bool system_active = false;
  {
    std::lock_guard<std::mutex> lock(session_mu_);
    managed = system_managed_;
    system_active = system_active_;
  }
  attempt.other_audio = port_.OtherAudioPlaying();
  attempt.silence_hint = port_.SecondaryAudioShouldBeSilencedHint();
  // Under CallKit its own activation gives the session back (after a phone call: its didActivate follows). It is never
  // relied on (AR007): at the retry chain's tick (CallKit has had a tick to do it), with the app in front and no other
  // audio playing, the take is over and the engine takes the session back itself. A phone call still on refuses it.
  attempt.without_callkit = managed && !system_active && by == ResumeBy::Retry && attempt.app == AppState::Active &&
                            !attempt.other_audio && !attempt.silence_hint;
  Port::Result active;
  if (managed && !attempt.without_callkit) {
    active.ok = system_active;
  } else {
    active = port_.SetActive(true);
  }
  attempt.active_ok = active.ok;
  attempt.error_code = active.code;
  if (!attempt.active_ok) {
    attempt.result = TryResult::Failed;
  } else if (!session_active_.load()) {
    if (!voice_active_.load() && !ring_active_.load()) {
      DeactivateAttempt(attempt.gen, kDeactivateRetries);
    }
    attempt.result = TryResult::Gone;
  } else if (session_gen_.load() != attempt.gen) {
    attempt.result = TryResult::Stale; // a newer activation took over
  } else if (!reapply && !AudioSession::IsInterrupted()) {
    attempt.result = TryResult::Already;
  } else {
    ApplyRoute(speakerphone_.load());
    LogRoute("resume");
    AudioSession::NotifyInterruptionEnded(); // no lock held; the handlers only set flags
    attempt.result = TryResult::Ok;
  }
  if (by != ResumeBy::Retry || attempt.result != TryResult::Failed) {
    LogAttempt(by, attempt);
  }
  return attempt;
}

namespace {

void EmitResumed(const logging::ShareWord by, const int tries, const std::chrono::milliseconds waited) {
  SessionLog().info << "AudioSession resumed by=" << by.view() << " tries=" << tries << " waited_ms=" << waited.count();
  logging::MetricsLine("call.audio_resume")
      .Add("result", "ok")
      .Add("by", by)
      .Add("tries", tries)
      .Add("waited_ms", waited)
      .Emit();
}

void LogChainStop(const ResumeRetryChain::StopReason reason) {
  SessionLog().info << "AudioSession retry chain stopped reason=" << ResumeRetryChain::Word(reason);
}

} // namespace

void IosAudioSession::ScheduleTick() {
  port_.PostResumeAfter(ResumeRetryChain::kInterval, [this] { RunTick(); });
}

/** On the resume queue: the chain's tick. One tick is pending at a time, and only while the chain runs. */
void IosAudioSession::RunTick() {
  const auto tick = chain_.OnTick(session_active_.load(), AudioSession::IsInterrupted(), app_state_.load());
  switch (tick.action) {
    case ResumeRetryChain::Action::Stop:
      LogChainStop(tick.stop);
      return;
    case ResumeRetryChain::Action::Skip:
      if (tick.log_skip || kRetryOnly) {
        SessionLog().info << "AudioSession retry skipped: app inactive skips=" << tick.skips;
      }
      ScheduleTick();
      return;
    case ResumeRetryChain::Action::Try:
      break;
  }
  const ResumeAttempt attempt = TryResume(ResumeBy::Retry, /*reapply=*/false);
  const auto outcome = chain_.OnTryResult(attempt.result, Clock::now());
  if (attempt.result == TryResult::Failed && (outcome.log_failure || kRetryOnly)) {
    LogAttempt(ResumeBy::Retry, attempt, outcome.failures);
  }
  if (attempt.result == TryResult::Ok) {
    EmitResumed(ByWord(ResumeBy::Retry), outcome.tries, outcome.waited);
  }
  if (outcome.reschedule) {
    ScheduleTick();
  } else {
    LogChainStop(outcome.stop);
  }
}

/** On the resume queue: an interruption began at `began_at`; starts the retry chain unless one runs. */
void IosAudioSession::BeginRetryChain(const Clock::time_point began_at) {
  if (chain_.OnBegan(began_at)) {
    SessionLog().info << "AudioSession retry chain started";
    ScheduleTick();
  }
}

/** On the resume queue: one resume attempt by something other than the retry chain. */
void IosAudioSession::RunResume(const ResumeBy by, const bool reapply) {
  const ResumeAttempt attempt = TryResume(by, reapply);
  if (attempt.result == TryResult::Ok) {
    EmitResumed(ByWord(by), 0, chain_.SinceBegan(Clock::now()));
    chain_.ClearBegan();
  } else if (!attempt.tried && session_active_.load()) {
    SessionLog().info << "AudioSession resume by=" << ByWord(by).view() << ": not interrupted, nothing to do";
  }
  if (by == ResumeBy::Reset && attempt.result == TryResult::Failed && session_active_.load()) {
    // The reset took the session and it cannot be had now: on hold until the chain gets it back.
    if (!AudioSession::IsInterrupted()) {
      AudioSession::NotifyInterruptionBegan();
    }
    BeginRetryChain(Clock::now());
  }
}

/**
 * A short holder's audio (a voice message, the incoming ring). Not while a call (or ringback) holds the session: the
 * call's session plays it. Cancels a call's pending delayed Deactivate (a new generation).
 */
void IosAudioSession::ActivateShort(const Port::Category category, const uint32_t options, std::atomic<bool>& holder,
                                    const char* what) {
  std::lock_guard<std::mutex> lock(session_mu_);
  if (session_active_.load()) {
    return;
  }
  session_gen_.fetch_add(1);
  const Port::Result category_result = port_.SetCategoryWithMode(category, Port::Mode::Default, options);
  if (!category_result.ok) {
    port_.ConsoleLog(std::string("AudioSession ") + what +
                     ": setCategory failed: code=" + std::to_string(category_result.code));
  }
  const Port::Result active = port_.SetActive(true);
  if (!active.ok) {
    port_.ConsoleLog(std::string("AudioSession ") + what + ": setActive failed: code=" + std::to_string(active.code));
  }
  holder.store(true);
  // What iOS ended up with, and where it sends the sound: silence on a car stereo or headphones is read from this.
  SessionLog().info << "AudioSession " << what << " activated: category=" << port_.CategoryForLog()
                    << " mode=" << port_.ModeForLog() << " options=" << port_.CategoryOptionsForLog()
                    << " set_category=" << OutcomeText(category_result) << " set_active=" << OutcomeText(active)
                    << " outputs=" << port_.OutputsForLog();
}

void IosAudioSession::ReleaseShort(std::atomic<bool>& holder) {
  if (!holder.exchange(false) || voice_active_.load() || ring_active_.load()) {
    return;
  }
  // Same busy retry as a call's Deactivate; it does nothing when a newer activation (a call) has the session.
  DeactivateAttempt(session_gen_.load(), kDeactivateRetries);
}

// `playback` ignores the ring/silent switch and uses the loudspeaker when nothing else is plugged in.
void IosAudioSession::ActivateForVoicePlayback() {
  ActivateShort(Port::Category::Playback, 0, voice_active_, "voice playback");
  if (voice_active_.load()) {
    voice_playback_.store(true);
  }
}

void IosAudioSession::ActivateForVoiceRecording() {
  ActivateShort(Port::Category::PlayAndRecord, Port::kDefaultToSpeaker | Port::kAllowBluetoothA2dp, voice_active_,
                "voice recording");
}

void IosAudioSession::ReleaseVoice() {
  voice_playback_.store(false);
  ReleaseShort(voice_active_);
}

// The ring as a phone's: out loud whatever the silent switch says (the app follows the ringer itself), over other
// apps' audio, which is ducked while it rings.
void IosAudioSession::ActivateForRing() {
  ActivateShort(Port::Category::Playback, Port::kMixWithOthers | Port::kDuckOthers, ring_active_, "ring");
}

void IosAudioSession::ReleaseRing() {
  ReleaseShort(ring_active_);
}

// The audio owner's steps (AR015, ao4). The owner walks its target with these on its thread, in DESIGN's order: the
// category, the activation, the output; the deactivation once nobody wants audio. The live session (a call, its
// ringback) keeps its bookkeeping of before (the generation, CallKit's activation, the retry chain); a short holder's
// (the ring, a clip) is the owner's claim, and its session is changed, never released and taken again.

namespace {

bool IsLiveShape(const audio_owner::SessionShape& shape) {
  return shape.category == audio_owner::SessionCategory::PlayAndRecord &&
         shape.mode == audio_owner::SessionMode::VoiceChat;
}

const char* ShortWhat(const audio_owner::SessionShape& shape) {
  if (shape.mixes_with_others) {
    return "ring";
  }
  return shape.category == audio_owner::SessionCategory::Playback ? "voice playback" : "voice recording";
}

} // namespace

SessionStepResult IosAudioSession::SetSessionCategory(const audio_owner::SessionShape& shape) {
  const NoteChangedOnReturn note;
  InstallObserversOnce();
  // iOS takes a category's options at the next setActive:YES (a mixable session made non-mixable stays mixable), and
  // each activation of before set its category first: the walk activates after every category step.
  SessionStepResult out;
  out.renew_activation = true;
  if (IsLiveShape(shape)) {
    ConfigureVoipSession();
    return out;
  }
  if (session_active_.load()) {
    // The call left and a short claim stays (a clip after the call): its session goes on, changed, not released.
    EndLiveSession();
  }
  Port::Category category = Port::Category::Playback;
  uint32_t options = 0;
  if (shape.mixes_with_others) {
    options = Port::kMixWithOthers;
    if (shape.ducks_others) {
      options |= Port::kDuckOthers;
    }
  } else if (shape.category == audio_owner::SessionCategory::PlayAndRecord) {
    category = Port::Category::PlayAndRecord;
    options = Port::kDefaultToSpeaker | Port::kAllowBluetoothA2dp;
  }
  const Port::Result result = port_.SetCategoryWithMode(category, Port::Mode::Default, options);
  if (!result.ok) {
    port_.ConsoleLog(std::string("AudioSession ") + ShortWhat(shape) +
                     ": setCategory failed: code=" + std::to_string(result.code));
    out.ok = false;
    out.code = result.code;
  }
  return out;
}

SessionStepResult IosAudioSession::ActivateSession(const audio_owner::SessionShape& shape) {
  const NoteChangedOnReturn note;
  SessionStepResult out;
  if (IsLiveShape(shape)) {
    const Port::Result active = ActivateLive();
    out.ok = active.ok;
    out.code = active.code;
    out.priority = !active.ok && active.code == kInsufficientPriority;
    return out;
  }
  Port::Result active;
  {
    std::lock_guard<std::mutex> lock(session_mu_);
    session_gen_.fetch_add(1);
    active = port_.SetActive(true);
    if (shape.mixes_with_others) {
      ring_active_.store(true);
    } else {
      voice_active_.store(true);
      voice_playback_.store(shape.category == audio_owner::SessionCategory::Playback);
    }
    mixable_active_.store(shape.mixes_with_others && active.ok);
  }
  if (!active.ok) {
    port_.ConsoleLog(std::string("AudioSession ") + ShortWhat(shape) +
                     ": setActive failed: code=" + std::to_string(active.code));
  }
  // What iOS ended up with, and where it sends the sound: silence on a car stereo or headphones is read from this.
  SessionLog().info << "AudioSession " << ShortWhat(shape) << " activated: category=" << port_.CategoryForLog()
                    << " mode=" << port_.ModeForLog() << " options=" << port_.CategoryOptionsForLog()
                    << " set_active=" << OutcomeText(active) << " outputs=" << port_.OutputsForLog();
  out.ok = active.ok;
  out.code = active.code;
  out.priority = !active.ok && active.code == kInsufficientPriority;
  return out;
}

void IosAudioSession::ApplySessionOutput(const AudioSession::AudioOutput output) {
  ApplyRoute(output == AudioSession::AudioOutput::Speaker);
  LogRoute("ActivateForVoip");
}

void IosAudioSession::DeactivateSession() {
  if (session_active_.load()) {
    Deactivate();
    mixable_active_.store(false);
    return;
  }
  voice_playback_.store(false);
  voice_active_.store(false);
  ring_active_.store(false);
  mixable_active_.store(false);
  // Same busy retry as a call's Deactivate; it does nothing when a newer activation has the session.
  DeactivateAttempt(session_gen_.load(), kDeactivateRetries);
}

/** The live session's bookkeeping ends while the session goes on for a short claim (Deactivate's, without setActive). */
void IosAudioSession::EndLiveSession() {
  session_active_.store(false);
  AudioSession::ClearInterruption();
  port_.PostResume([this] { chain_.ClearBegan(); });
  (void)port_.OverrideOutputToSpeaker(false);
}

std::vector<AudioSession::AudioOutput> IosAudioSession::Outputs() {
  using Output = AudioSession::AudioOutput;
  // An iPhone has its receiver and its loudspeaker; a headset or a Bluetooth device is listed while it is the route.
  std::vector<Output> outputs{Output::Earpiece, Output::Speaker};
  const Output now = CurrentOutput();
  if (now != Output::Unknown && now != Output::Earpiece && now != Output::Speaker) {
    outputs.push_back(now);
  }
  return outputs;
}

bool IosAudioSession::LetGoOwnMixableActivation() {
  for (int tries = 0; tries < kLetGoTries; ++tries) {
    Port::Result result;
    {
      std::lock_guard<std::mutex> lock(session_mu_);
      if (!mixable_active_.load()) {
        return false;
      }
      result = port_.SetActive(false);
      if (result.ok) {
        mixable_active_.store(false);
        ring_active_.store(false);
      }
    }
    if (result.ok) {
      SessionLog().info << "AudioSession let our ring's activation go: refused for priority while it stood";
      return true;
    }
    if (!result.busy) {
      SessionLog().warning << "AudioSession letting the ring's activation go failed code=" << result.code;
      return false;
    }
    std::this_thread::sleep_for(kLetGoRetry);
  }
  SessionLog().warning << "AudioSession letting the ring's activation go: still busy";
  return false;
}

void IosAudioSession::ResumeForPriority() {
  PostResume(ResumeBy::Priority, /*reapply=*/false);
}

std::function<void()> IosAudioSession::Reconcile(const int64_t now_ms) {
  port_.PostResume([this, now_ms] { ReconcileSettings(now_ms); });
  return {};
}

void IosAudioSession::EndReconcile(const int64_t now_ms) {
  port_.PostResume([this, now_ms] {
    rewritten_.End(now_ms);
    AudioSession::PublishReconcileReport(std::nullopt);
  });
}

namespace {

/**
 * What the call needs of the session as the OS has it (AR014): a category with input (the mic), and the output the
 * call chose. Speaker chosen: not the earpiece. Earpiece chosen: no "default to speaker" (a rewrite that moves the
 * call to the loudspeaker); the loudspeaker itself is not a mismatch, as a device without an earpiece plays there.
 * The mode and the Bluetooth bit are not read: the voice-processing unit cancels echo whatever the mode, and the OS
 * may report its own choice of both, which a repair would fight every 30 s (a glitch each time).
 */
bool CallsSession(const Port::Settings& os, const bool speaker, const IosPortType output) {
  if (os.category != Port::Category::PlayAndRecord) {
    return false;
  }
  if (speaker) {
    return output != IosPortType::Receiver;
  }
  return (os.options & Port::kDefaultToSpeaker) == 0;
}

} // namespace

/**
 * The reconciliation's session step (AR006, G3), on the resume queue: what the call needs of the session (above)
 * against what the OS has. Someone else in the process (an SDL stream, R10) may have rewritten it: set the call's
 * session again, with its route. A category without input stopped the mic: the interruption handlers reopen it. While
 * the OS holds the session the resume sets it again; nothing is read then.
 */
void IosAudioSession::ReconcileSettings(const int64_t now_ms) {
  if (!session_active_.load() || AudioSession::IsInterrupted()) {
    return;
  }
  const Port::Settings os = port_.ReadSettings();
  const bool speaker = speakerphone_.load();
  const IosPortType output = port_.OutputPort();
  const bool category_ok = os.category == Port::Category::PlayAndRecord;
  if (CallsSession(os, speaker, output)) {
    rewritten_.Gone(now_ms);
    AudioSession::PublishReconcileReport(std::nullopt);
    return;
  }
  const bool repair = rewritten_.Seen(
      now_ms,
      SettingsText(os) + " speaker_wanted=" + (speaker ? "1" : "0") + " output=" + std::string(PortWord(output).view()),
      "set the call's session again");
  AudioSession::PublishReconcileReport(ReconcileMismatch::OldestReported(now_ms, {&rewritten_}));
  if (!repair) {
    return;
  }
  ConfigureVoipSession();
  ApplyRoute(speaker);
  LogRoute("reconcile");
  if (!category_ok) {
    AudioSession::NotifyInterruptionEnded();
  }
}

std::string IosAudioSession::RouteStateForLog() {
  return std::string("speaker_wanted=") + (speakerphone_.load() ? "1" : "0") +
         " output=" + std::string(PortWord(port_.OutputPort()).view());
}

AudioSession::AudioOutput IosAudioSession::CurrentOutput() {
  using Output = AudioSession::AudioOutput;
  if (!session_active_.load()) {
    return Output::Unknown;
  }
  switch (port_.OutputPort()) {
    case IosPortType::None:
      return Output::Unknown;
    case IosPortType::Receiver:
      return Output::Earpiece;
    case IosPortType::Speaker:
      return Output::Speaker;
    case IosPortType::Headphones:
    case IosPortType::UsbAudio:
    case IosPortType::LineOut:
      return Output::Wired;
    case IosPortType::BluetoothHfp:
    case IosPortType::BluetoothA2dp:
    case IosPortType::BluetoothLe:
      return Output::Bluetooth;
    default:
      return Output::Other;
  }
}

void IosAudioSession::SetSpeakerphoneOn(const bool on) {
  speakerphone_.store(on);
  if (!session_active_.load()) {
    SessionLog().info << "AudioSession speaker choice=" << (on ? 1 : 0) << " (kept for the next activation)";
    return;
  }
  const Port::Result category = port_.SetCategory(Port::Category::PlayAndRecord, VoipOptions(on));
  if (!category.ok) {
    LogConfigureFailure("speaker category", category);
  }
  const Port::Result mode = port_.SetMode(ModeForRoute(on));
  if (!mode.ok) {
    LogConfigureFailure("speaker mode", mode);
  }
  ApplyRoute(on);
  LogRoute("SetSpeakerphoneOn");
}

void IosAudioSession::NotifyVoiceProcessingStarted(const double sample_rate, const int channels, const int bypass,
                                                   const int agc) {
  // Developer log only. Runs on the audio device thread right after the unit started: no session_mu_ (the activation
  // path holds it) and no AVAudioSession read here (those can block on the media server), so the line is written from a
  // background queue. Once per unit start, never per audio callback.
  const bool managed = system_managed_.load();
  const bool system_active = system_active_.load();
  port_.PostBackground([this, sample_rate, channels, bypass, agc, managed, system_active] {
    SessionLog().info << "vpio started sr=" << static_cast<long>(sample_rate) << " ch=" << channels
                      << " bypass=" << bypass << " agc=" << agc << " category=" << port_.CategoryForLog()
                      << " mode=" << port_.ModeForLog() << " system_managed=" << (managed ? 1 : 0)
                      << " system_active=" << (system_active ? 1 : 0);
  });
}

void IosAudioSession::NoteToneStreamClosed(const char* holder, const int64_t since_stop_ms) {
  // Developer log only, from the device thread right after the close; no AVAudioSession read, nothing blocks.
  if (!AudioSession::DiagnosticsEnabled() || holder == nullptr || std::strncmp(holder, "ring", 4) != 0) {
    return;
  }
  SessionLog().info << "tone stream closed holder=" << holder << " since_stop_ms=" << since_stop_ms
                    << " t_ms=" << port_.UptimeMs();
}

IosAudioSession::State IosAudioSession::StateForTest() const {
  State state;
  state.session_active = session_active_.load();
  state.session_gen = session_gen_.load();
  state.voice_active = voice_active_.load();
  state.voice_playback = voice_playback_.load();
  state.ring_active = ring_active_.load();
  state.system_managed = system_managed_.load();
  state.system_active = system_active_.load();
  state.speakerphone = speakerphone_.load();
  return state;
}

} // namespace pp::media
