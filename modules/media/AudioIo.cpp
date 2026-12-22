#include "media/AudioIo.h"
#include "media/MicPermission.h"
#include "media/AudioSession.h"
#include "media/AudioOwnerTarget.h"
#include "media/CaptureStarvePolicy.h"
#include "media/SessionInactiveError.h"
#include "media/MediaThreadName.h"
#include "media/PlatformLog.h"
#include "common/Metrics.h"
#include "common/Logger.h"
#include "common/Utilities.h"
#include "common/LogText.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <utility>
#include "media/types/Names.h"

namespace pp::media {

using namespace audio_io;

namespace {

/** Keep ~60 ms queued in the device (spec §1); above ~120 ms skip a slot to shed latency. */
constexpr int kPlayoutTargetQueuedBytes = 3 * kFrameBytes;
constexpr int kPlayoutHighWaterBytes = 6 * kFrameBytes;
/** How often a session waiting for a busy or stuck device asks the arbiter again (L016). */
constexpr auto kDeviceRetryPoll = std::chrono::milliseconds(100);
/** A new session's first mic open waits this long for the previous session to let the mic go. */
constexpr auto kMicHandoverWait = std::chrono::milliseconds(1500);
/** An audio rebuild waits at most this long for SDL's main thread to run it (it is then not run). */
constexpr auto kAudioResetBudget = std::chrono::milliseconds(1500);
/**
 * After a rebuild that did not run (main thread late, a device held), the next try waits this long — not every
 * starve window (2 s) while the main thread is held up.
 */
constexpr int64_t kAudioResetRetryAfterMissMs = 10000;
/** Rebuilds that did not run (main thread late, a device held) per call: then the mic counts as lost. */
constexpr int kMaxAudioResetMisses = 2;
/** The session's reconciliation step runs this often (DESIGN § Device reconciliation: the call's one-second tick). */
constexpr int64_t kReconcileEveryMs = 1000;
/** A call's end waits at most this long for its audio closes before the OS route goes back (Android). */
constexpr auto kEndDrainBudget = std::chrono::milliseconds(1000);

/** The engine's log channel: the device lines read as they always did. */
/** The mic-health floor (MicLevel::kSilentPeakDbfs, −90 dBFS) as a 16-bit peak: ±1 is below it, ±2 above. */
constexpr int kSilentPeak = 1;
static_assert(audio_owner::MicLevel::kSilentPeakDbfs > -90.31F && audio_owner::MicLevel::kSilentPeakDbfs < -84.29F,
              "kSilentPeak follows the floor: a peak of 1 is -90.3 dBFS, of 2 is -84.3 dBFS");

logging::Logger& IoLog() {
  static logging::Logger log = logging::getLogger("MediaEngine");
  return log;
}

int64_t MsSince(const std::chrono::steady_clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
}

/** `device.audio_reset` result word. */
logging::ShareWord AudioResetWord(const AudioResetResult result) {
  switch (result) {
    case AudioResetResult::Ok:
      return "ok";
    case AudioResetResult::Busy:
      return "busy";
    case AudioResetResult::Timeout:
      return "timeout";
    case AudioResetResult::Stuck:
      return "stuck";
    case AudioResetResult::Failed:
      return "failed";
    case AudioResetResult::Unsupported:
      return "unsupported";
  }
  return "failed";
}

} // namespace

/** reopening_ for a scope (io thread). */
struct AudioIo::ReopeningScope {
  explicit ReopeningScope(std::atomic<bool>& flag) : flag_(flag) { flag_.store(true, std::memory_order_release); }
  ~ReopeningScope() { flag_.store(false, std::memory_order_release); }
  ReopeningScope(const ReopeningScope&) = delete;
  ReopeningScope& operator=(const ReopeningScope&) = delete;

private:
  std::atomic<bool>& flag_;
};

AudioIo::AudioIo(const Options options, AudioIoClient& client) : options_(options), client_(client) {}

AudioIo::~AudioIo() {
  SignalStop();
  JoinIo("audio io destroyed");
  JoinPlayout("audio io destroyed");
  ReleaseSession(); // a claim still held is taken back before the destructor returns, as the hold's was
}

bool AudioIo::SkipOpen() const {
  return options_.skip_device_open && options_.skip_device_open->load(std::memory_order_relaxed);
}

/**
 * The mic closes before an OS route change and a call's end waits for its audio closes before the route goes back:
 * Android only (the OS disconnects an open recording stream on a route change, and SDL then never gives it back).
 */
bool AudioIo::CaptureClosesBeforeRouteChange() const {
  const int forced =
      options_.capture_closes_before_route ? options_.capture_closes_before_route->load(std::memory_order_relaxed) : -1;
  return forced >= 0 ? forced != 0 : AudioSession::SpeakerToggleNeedsDeviceReopen();
}

/** The io thread: the call's claim on the OS session, posted at the first open and served again at each reopen; the
 *  devices open once the owner has served it. Never under the client's media lock. */
void AudioIo::ActivateSession() {
  AudioOwner& owner = AudioOwner::Instance();
  if (voip_claim_) {
    owner.Reapply(voip_claim_);
  } else {
    voip_claim_ = owner.Post(AudioOwner::ClaimKind::Call, holder_);
  }
  voip_claim_.WaitApplied();
  // What the call wants and what the route is after it (the route push itself is the session's decision).
  if (const std::string route = AudioSession::RouteStateForLog(); !route.empty()) {
    IoLog().info << "audio session held by " << pp::logging::LogId(holder_) << " " << route;
  }
}

void AudioIo::ReleaseSession() {
  voip_claim_.Release();
  voip_claim_.WaitApplied();
}

void AudioIo::Start(const Spec spec, std::string holder) {
  // Precondition: no thread joinable (JoinIo / JoinPlayout outside the client's media mutex).
  spec_ = spec;
  holder_ = std::move(holder);
  DropPendingRoute();
  capture_lost_.store(false, std::memory_order_relaxed);
  capture_running_ = true;
  reopen_requested_.store(false, std::memory_order_relaxed);
  reopen_retry_voice_.store(false, std::memory_order_relaxed);
  pair_asked_ = std::make_shared<std::atomic<bool>>(false); // an ask for the session before is not this one's
  route_repair_due_ = std::make_shared<std::atomic<bool>>(false);
  mic_silent_ms_.store(0, std::memory_order_relaxed);
  voice_duplex_opened_ = false;
  vpio_disabled_for_session_.store(false, std::memory_order_relaxed);
  io_stage_.Set(MediaThreadStage::Idle);
  io_thread_ = std::thread([this]() { RunIo(); });
  if (spec_.playback) {
    playout_running_ = true;
    playout_stage_.Set(MediaThreadStage::Idle);
    playout_thread_ = std::thread([this]() { RunPlayout(); });
  }
}

void AudioIo::SignalStop() {
  capture_running_ = false;
  playout_running_ = false;
}

void AudioIo::JoinIo(const char* context) {
  capture_running_ = false;
  JoinThreadWatched(io_thread_, context, "capture", io_stage_, [this]() { LetDevicesGo(); });
}

void AudioIo::JoinPlayout(const char* context) {
  playout_running_ = false;
  JoinThreadWatched(playout_thread_, context, "playout", playout_stage_, [this]() { LetDevicesGo(); });
}

/**
 * A stopping session's thread is stuck in a device call (a read that never returns): the next call gets the devices
 * now (I4). They close once the thread is out and the leases go, as on any stop.
 */
void AudioIo::LetDevicesGo() {
  LeaseView view;
  {
    std::lock_guard lock(health_mu_);
    view = lease_view_;
  }
  IoLog().warning << "audio stop stuck in a device call — the devices are let go for the next holder";
  view.mic.LetGo();
  view.speaker.LetGo();
}

bool AudioIo::ThreadsJoinable() const {
  return io_thread_.joinable() || playout_thread_.joinable();
}

/** Release device leases only (the OS session stays). Closes run on the arbiter's device thread. */
void AudioIo::CloseDevicesLocked() {
  vpio_underruns_closed_.fetch_add(vpio_underruns_live_.exchange(0, std::memory_order_acq_rel),
                                   std::memory_order_acq_rel);
  mic_lease_.reset();
  speaker_lease_.reset();
  capture_available_ = false;
  PublishLeasesLocked();
}

/** Under mu_, after the leases change: what the health read sees of them. */
void AudioIo::PublishLeasesLocked() {
  LeaseView view;
  view.mic = mic_lease_ ? mic_lease_->Handle() : AudioLeaseHandle();
  view.speaker = speaker_lease_ ? speaker_lease_->Handle() : AudioLeaseHandle();
  view.voice = speaker_lease_ && speaker_lease_->IsVoiceDuplex();
  std::lock_guard lock(health_mu_);
  lease_view_ = std::move(view);
}

void AudioIo::Release() {
  SignalStop();
  if (spec_.capture && !SkipOpen()) {
    AudioSession::EndReconcile(util::MonotonicNowMs());
  }
  reopen_requested_.store(false, std::memory_order_relaxed);
  DropPendingRoute(); // a route change not yet run never runs after the session (nor after Deactivate)
  std::lock_guard lock(mu_);
  CloseDevicesLocked();
  vpio_underruns_closed_ = 0;
  vpio_underruns_live_ = 0;
}

/**
 * Retire thread: on Android the OS route goes back (Deactivate) only after this session's mic is closed — else the OS
 * disconnects the still-open recording stream and SDL never gives the mic back (the next call is silent). At most
 * kEndDrainBudget: then the route goes back anyway and the next call's rebuild recovers the mic.
 */
void AudioIo::DrainBeforeRouteReset() {
  if (!options_.devices || !CaptureClosesBeforeRouteChange()) {
    return;
  }
  const auto from = std::chrono::steady_clock::now();
  if (!Devices().DrainAudio(kEndDrainBudget)) {
    const int64_t ms = MsSince(from);
    IoLog().warning << "media stop: audio closes still running after " << ms
                    << "ms — the route goes back anyway; the next call may need an audio rebuild";
    logging::MetricsLine("device.audio_drain").Add("result", "timeout").Add("ms", ms).Emit();
  }
}

/** A route change waiting for the io thread is dropped (stop path, a new io loop). */
void AudioIo::DropPendingRoute() {
  std::lock_guard lock(route_mu_);
  if (pending_route_) {
    // A speaker tap the io thread had not run yet: it never reaches the OS (the screen falls back to the route).
    IoLog().info << "audio route change dropped before it ran";
  }
  pending_route_ = nullptr;
  route_state_.store(static_cast<int>(IMediaView::AudioRouteChange::None), std::memory_order_release);
}

void AudioIo::RequestReopen(const bool retry_voice) {
  if (retry_voice) {
    reopen_retry_voice_.store(true, std::memory_order_release);
  }
  reopen_requested_.store(true, std::memory_order_release);
}

bool AudioIo::RequestRouteChange(std::function<void()>& apply) {
  std::lock_guard lock(route_mu_);
  if (!capture_running_.load(std::memory_order_acquire)) {
    return false;
  }
  const bool replaced = static_cast<bool>(pending_route_);
  pending_route_ = std::move(apply); // only the latest intent
  IoLog().info << "audio route change queued for the capture thread" << (replaced ? " (replaces one)" : "");
  int idle = static_cast<int>(IMediaView::AudioRouteChange::None);
  (void)route_state_.compare_exchange_strong(idle, static_cast<int>(IMediaView::AudioRouteChange::Queued),
                                             std::memory_order_acq_rel);
  return true;
}

AudioIo::PendingRoute AudioIo::TakePendingRoute() {
  std::lock_guard lock(route_mu_);
  PendingRoute taken;
  if (pending_route_) {
    taken.holder = holder_;
    taken.apply = std::move(pending_route_);
    pending_route_ = nullptr;
    route_state_.store(static_cast<int>(IMediaView::AudioRouteChange::None), std::memory_order_release);
  }
  return taken;
}

IMediaView::AudioRouteChange AudioIo::RouteChangeState() const {
  return static_cast<IMediaView::AudioRouteChange>(route_state_.load(std::memory_order_acquire));
}

bool AudioIo::CaptureAvailable() const {
  return capture_available_.load(std::memory_order_acquire);
}

/** Never waits on a device call (I5): no mu_, no lease — the published view and atomics only. */
AudioIo::Health AudioIo::ReadHealth() const {
  Health h;
  LeaseView view;
  {
    std::lock_guard lock(health_mu_);
    view = lease_view_;
  }
  const bool mic_open = view.mic.HasDevice();
  h.audio_io = view.voice ? "vpio" : ((mic_open || view.speaker.HasDevice()) ? "sdl" : "none");
  h.io_underruns =
      vpio_underruns_closed_.load(std::memory_order_acquire) + vpio_underruns_live_.load(std::memory_order_acquire);
  h.capture_available = capture_available_.load(std::memory_order_acquire);
  h.capture_device_open = mic_open;
  h.capture_lost = capture_lost_.load(std::memory_order_acquire);
  // Opening or re-opening audio (read only: the io thread's stage and its reopen flags).
  h.opening = io_stage_.In(MediaThreadStage::OpenDevices) || reopening_.load(std::memory_order_acquire) ||
              reopen_requested_.load(std::memory_order_acquire);
  h.route_change_pending =
      route_state_.load(std::memory_order_acquire) != static_cast<int>(IMediaView::AudioRouteChange::None);
  h.mic_silent_ms = mic_silent_ms_.load(std::memory_order_acquire);
  return h;
}

/** io thread only. Null when refused by policy (logged) — the session runs without it. */
std::unique_ptr<AudioDeviceLease> AudioIo::AcquireLease(const MediaDeviceKind kind, const std::string& holder) {
  AudioLeaseRequest request;
  request.kind = kind;
  request.holder = holder;
  request.format = AudioDeviceFormat{kSampleRate, kChannels};
  request.still_wanted = [this]() { return capture_running_.load(std::memory_order_acquire); };
  auto lease = Devices().AcquireAudio(request);
  if (!lease) {
    PlatformLog("MediaEngine: %s refused: %s", MediaDeviceKindName(kind), lease.error().message.c_str());
    start_refused_inactive_ = start_refused_inactive_ || IsSessionInactiveError(lease.error().message);
    return nullptr;
  }
  return std::move(*lease);
}

/**
 * io thread only: take the leases the session spec asks for (first open), or reopen held ones and retry missing ones
 * (`reopen` — speaker route change, starved capture, SoftMigrate). Device open / close itself runs on the arbiter's
 * device thread and may block on the OS mic permission prompt — never on UI, relay IO or the mesh host thread.
 */
Roe<void> AudioIo::EnsureLeases(const bool reopen, const bool retry_voice) {
  std::unique_ptr<AudioDeviceLease> mic;
  std::unique_ptr<AudioDeviceLease> speaker;
  {
    std::lock_guard lock(mu_);
    // A voice-processing pair is one unit: re-acquired whole on reopen (never Reopen'd per half).
    if (reopen &&
        ((mic_lease_ && mic_lease_->IsVoiceDuplex()) || (speaker_lease_ && speaker_lease_->IsVoiceDuplex()))) {
      CloseDevicesLocked();
    } else if (reopen && retry_voice && (voice_duplex_opened_ || Devices().HasVoiceUnit().value_or(false)) &&
               (mic_lease_ || speaker_lease_) && !vpio_disabled_for_session_.load(std::memory_order_acquire)) {
      // The device has the unit (it opened before, or it failed at the start for a reason of the moment: G16).
      // Fell back to separate devices while voice processing was meant to run: let them go so the pair is tried.
      IoLog().info << "audio reopen: trying voice processing again";
      CloseDevicesLocked();
    }
    mic = std::move(mic_lease_);
    speaker = std::move(speaker_lease_);
    capture_available_ = false;
    PublishLeasesLocked();
  }
  const bool voip = spec_.capture && !SkipOpen();
  if (voip) {
    // VoIP audio session only when the mic is ours (a playback-only viewer is not a call).
    // Re-asserted on reopen too: Android route changes can drop MODE_IN_COMMUNICATION. A caller ringback holds the
    // session too, apart: its release never ends this call's (each is its own claim, AudioOwner).
    if (reopen) {
      // Activating may touch the OS route (communication mode): the mic goes first (Android).
      CloseMicBeforeRoute(mic.get());
    }
    AudioSession::ApplyCaptureAudioHints();
    ActivateSession();
  }
  if (!reopen && spec_.capture && !mic) {
    WaitForMicHandover();
  }
  const bool just_opened = TryAcquireVoiceDuplex(mic, speaker);
  const auto ensure = [&](bool wanted, MediaDeviceKind kind, std::unique_ptr<AudioDeviceLease>& lease) {
    if (!wanted || !capture_running_.load(std::memory_order_acquire) || just_opened) {
      return;
    }
    if (lease) {
      if (!lease->IsVoiceDuplex()) {
        (void)lease->Reopen();
      }
    } else {
      lease = AcquireLease(kind, holder_);
    }
  };
  ensure(spec_.capture, MediaDeviceKind::Mic, mic);
  ensure(spec_.playback, MediaDeviceKind::Speaker, speaker);
  if (!capture_running_.load(std::memory_order_acquire)) {
    return Error("media session stopped"); // leases release on scope exit
  }
  const bool voice = mic && mic->IsVoiceDuplex();
  if (voip && !voice) {
    // SDL's coreaudio backend rewrites the AVAudioSession category/options with ModeDefault and DefaultToSpeaker when
    // it opens devices. Re-apply our VoiceChat mode + earpiece route.
    ActivateSession();
  }
  if (speaker && !speaker->HasDevice()) {
    // Headless CI / no default device: still run silence TX (same as no-capture path).
    PlatformLog("MediaEngine: no playback device — RX muted; capture/silence TX still active: %s",
                speaker->OpenError().c_str());
  }
  {
    std::lock_guard lock(mu_);
    mic_lease_ = std::move(mic);
    speaker_lease_ = std::move(speaker);
    capture_available_ = mic_lease_ && mic_lease_->HasDevice();
    PublishLeasesLocked();
    waiting_.store((spec_.capture && !mic_lease_) || (spec_.playback && !speaker_lease_), std::memory_order_release);
  }
  client_.OnCaptureOpened();
  if (voip) {
    ReportDevicesToOwner();
  }
  return {};
}

void AudioIo::ReportDevicesToOwner() {
  bool voice = false;
  bool any = false;
  {
    std::lock_guard lock(mu_);
    voice = mic_lease_ && mic_lease_->IsVoiceDuplex();
    any = mic_lease_ || speaker_lease_;
  }
  if (!any) {
    return;
  }
  AudioOwner::Instance().ReportDevices(
      voip_claim_, voice ? AudioOwner::DeviceSet::VoicePair : AudioOwner::DeviceSet::Separate,
      Devices().HasVoiceUnit().value_or(false), vpio_disabled_for_session_.load(std::memory_order_acquire),
      [asked = pair_asked_] { asked->store(true, std::memory_order_release); },
      [asked = owner_reopen_asked_] { asked->store(true, std::memory_order_release); });
}

/** Android: close the separate mic (kept leased; the next Reopen opens it) and wait, before an OS route change. */
void AudioIo::CloseMicBeforeRoute(AudioDeviceLease* mic) {
  if (!mic || mic->IsVoiceDuplex() || !CaptureClosesBeforeRouteChange()) {
    return;
  }
  if (auto closed = mic->CloseEndpoint(); !closed) {
    IoLog().warning << "mic close before the route change failed: " << closed.error().message;
  }
}

/**
 * io thread: the queued route change, around the devices — mic closed, `apply` (the OS route), then the leases
 * reopened. True when one ran.
 */
bool AudioIo::RunPendingRouteChange() {
  std::function<void()> apply;
  {
    std::lock_guard lock(route_mu_);
    if (!pending_route_) {
      return false;
    }
    apply = std::move(pending_route_);
    pending_route_ = nullptr;
    route_state_.store(static_cast<int>(IMediaView::AudioRouteChange::Running), std::memory_order_release);
  }
  IoLog().info << "audio route change: mic closed first";
  {
    std::lock_guard lock(mu_);
    capture_available_ = false;
  }
  CloseMicBeforeRoute(mic_lease_.get());
  // Runs even while the OS has the session: on Android the tap is what asks for the call's audio focus again.
  apply();
  if (AudioSession::IsInterrupted()) {
    // Every open fails while the OS has the session: the interruption's end reopens.
    reopen_requested_.store(true, std::memory_order_release);
  } else {
    reopen_requested_.store(false, std::memory_order_release); // this reopen covers one asked for
    if (auto audio = EnsureLeases(/*reopen=*/true); !audio) {
      PlatformLog("MediaEngine: audio reopen after the route change failed: %s", audio.error().message.c_str());
    }
  }
  std::lock_guard lock(route_mu_);
  route_state_.store(
      static_cast<int>(pending_route_ ? IMediaView::AudioRouteChange::Queued : IMediaView::AudioRouteChange::None),
      std::memory_order_release);
  return true;
}

/**
 * io thread: release this session's audio devices, rebuild the backend's audio stack (Android: a fresh SDL default
 * recording device), take the devices again. The lock covers only the release.
 */
AudioResetResult AudioIo::ResetAndReacquire() {
  {
    std::lock_guard lock(mu_);
    CloseDevicesLocked();
  }
  const auto from = std::chrono::steady_clock::now();
  std::string why;
  const AudioResetResult result = Devices().ResetAudio(kAudioResetBudget, &why);
  const int64_t ms = MsSince(from);
  IoLog().warning << "audio reset: no capture after a reopen — rebuilt the audio devices result="
                  << AudioResetResultName(result) << " ms=" << ms << (why.empty() ? "" : " why=") << why;
  logging::MetricsLine("device.audio_reset")
      .Add("result", AudioResetWord(result))
      .Add("ms", ms)
      .Add("still_running", result == AudioResetResult::Stuck)
      .Emit();
  if (result == AudioResetResult::Stuck) {
    // The rebuild may still be tearing the audio stack down: no open now (it would queue behind it). The waiting path
    // takes the devices again once the arbiter answers (CanAcquire), without blocking this thread.
    waiting_.store(true, std::memory_order_release);
    return result;
  }
  if (auto audio = EnsureLeases(/*reopen=*/false); !audio) {
    PlatformLog("MediaEngine: audio devices after the rebuild: %s", audio.error().message.c_str());
  }
  return result;
}

/**
 * The session before this one (a call that just ended, or the one this replaced) may still be letting the mic go on
 * its own thread: give it a moment, so this session gets the mic — and the voice-processing pair — at its first open
 * rather than at a retry.
 */
void AudioIo::WaitForMicHandover() {
  const auto deadline = std::chrono::steady_clock::now() + kMicHandoverWait;
  while (!Devices().CanAcquire(MediaDeviceKind::Mic) && capture_running_.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

/** The devices a waiting session was refused can be granted now. */
bool AudioIo::WaitedDevicesGrantable() {
  bool need_mic = false;
  bool need_speaker = false;
  {
    std::lock_guard lock(mu_);
    need_mic = spec_.capture && !mic_lease_;
    need_speaker = spec_.playback && !speaker_lease_;
  }
  return (!need_mic || Devices().CanAcquire(MediaDeviceKind::Mic)) &&
         (!need_speaker || Devices().CanAcquire(MediaDeviceKind::Speaker));
}

/**
 * Duplex calls take mic + speaker from one OS voice-processing unit (echo cancellation) when the backend has one
 * (Apple VPIO on macOS / iOS; other platforms say "unsupported"); otherwise — or once disabled for this call —
 * separate leases follow.
 */
bool AudioIo::TryAcquireVoiceDuplex(std::unique_ptr<AudioDeviceLease>& mic,
                                    std::unique_ptr<AudioDeviceLease>& speaker) {
  if (!spec_.capture || !spec_.playback || mic || speaker || SkipOpen() ||
      !capture_running_.load(std::memory_order_acquire)) {
    return false;
  }
  if (vpio_disabled_for_session_.load(std::memory_order_acquire)) {
    IoLog().info << "audio_io=sdl reason=vpio disabled for call (capture starved)";
    return false;
  }
  AudioLeaseRequest request;
  request.holder = holder_;
  request.format = AudioDeviceFormat{kSampleRate, kChannels};
  request.still_wanted = [this]() { return capture_running_.load(std::memory_order_acquire); };
  // Without the unit, separate devices under the same holds: another session never takes the mic in between.
  request.separate_if_no_voice_unit = true;
  auto pair = Devices().AcquireVoiceDuplex(request);
  if (!pair) {
    IoLog().info << "audio_io=sdl reason=" << pair.error().message;
    start_refused_inactive_ = start_refused_inactive_ || IsSessionInactiveError(pair.error().message);
    return false;
  }
  start_refused_inactive_ = start_refused_inactive_ || IsSessionInactiveError(pair->separate_because);
  if (pair->separate_because.empty()) {
    IoLog().info << "audio_io=vpio (voice processing: echo cancellation on)";
    voice_duplex_opened_ = true;
  } else {
    IoLog().info << "audio_io=sdl reason=" << pair->separate_because;
  }
  mic = std::move(pair->mic);
  speaker = std::move(pair->speaker);
  return true;
}

void AudioIo::RunIo() {
  SetMediaThreadName("pp.capture");
  // Device open (and OS mic prompts) stay on this worker so the session's user (a call's accept) can finish its
  // signaling without freezing UI or the mesh.
  io_stage_.Set(MediaThreadStage::OpenDevices);
  if (auto audio = EnsureLeases(/*reopen=*/false); !audio) {
    PlatformLog("MediaEngine: audio devices: %s", audio.error().message.c_str());
  } else if (!capture_available_) {
    IoLog().info << "started without capture device — sending silence; playback still active";
  }
  if (!capture_running_.load()) {
    io_stage_.Set(MediaThreadStage::Exiting);
    return;
  }

  std::vector<int16_t> pcm(static_cast<size_t>(kPacketSamples));
  std::vector<int16_t> pending;
  pending.reserve(static_cast<size_t>(kPacketSamples) * 2);
  int64_t last_capture_pcm_ms = util::MonotonicNowMs();
  int64_t last_capture_starve_reopen_ms = 0;
  // When the audio devices were last (re)opened: voice processing gets a warm-up.
  int64_t capture_opened_ms = last_capture_pcm_ms;
  // I3: consecutive starvation-triggered reopens while on voice processing; 3 in a row falls back to SDL for the rest
  // of this call. io-thread-local.
  int vpio_starve_reopens = 0;
  int64_t last_audio_retry_ms = 0;
  bool reopen_deferred_logged = false; // once per interruption
  // A reopen that brings nothing back escalates to an audio rebuild (Android: SDL's default recording device died).
  // PCM arrived since the devices were last (re)opened:
  bool pcm_since_open = false;
  // Starvation reopens since PCM last arrived (the rebuild's own open counts as one).
  int reopens_without_pcm = 0;
  // A rebuild ran and no PCM came since: no second one until PCM comes back.
  bool reset_ran = false;
  bool reset_wanted = false;
  // When a rebuild last did not run (main thread late, a device held): the next try waits.
  int64_t last_reset_miss_ms = 0;
  // Rebuilds that did not run this call; at kMaxAudioResetMisses (or one stuck) no more are tried.
  int reset_misses = 0;
  bool reset_disabled = false;
  // When the last rebuild ran, until PCM comes back (the recovery metric).
  int64_t reset_ok_ms = 0;
  // A mic of its own (phones): exact zeros, or no device at all, are a broken mic (HasOwnMic). When a frame last held
  // any signal (on other devices: when PCM last arrived).
  const bool own_mic = AudioSession::HasOwnMic();
  int64_t last_signal_ms = last_capture_pcm_ms;
  // The mic's level (DESIGN § Mic health is a level): since when every packet's peak stayed below the silence floor
  // (0: the last one was above it), whether any packet since the open was above it, whether the stretch held anything
  // but exact zeros (those are G5's rule's), and the level repairs that changed nothing since the last disturbance.
  int64_t below_floor_since_ms = 0;
  int64_t disturbance_at_silence_ms = 0; // the owner's last disturbance when the stretch began
  bool level_signal_since_open = false;
  bool stretch_above_zero = false;
  int unchanged_level_repairs = 0;
  int64_t level_repairs_disturbance_ms = -1;
  // The session taken (DESIGN § The session taken): whether the call's devices run, as last told to the owner (none:
  // nothing told since the last open, so a unit still stopped after a repair is told again).
  std::optional<bool> told_stopped;
  const bool watch_cadence = AudioSession::VoiceUnitStopsWithSession();
  // The devices were just (re)opened: the starvation, silence and warm-up clocks start over.
  const auto opened = [&]() {
    told_stopped.reset();
    last_capture_pcm_ms = util::MonotonicNowMs();
    last_signal_ms = last_capture_pcm_ms;
    capture_opened_ms = last_capture_pcm_ms;
    pcm_since_open = false;
    below_floor_since_ms = 0;
    level_signal_since_open = false;
    stretch_above_zero = false;
  };
  const auto report_silence = [&](const int64_t silent_ms) {
    // Rounded to a tenth of a second: the owner publishes it, and each value is a new publish.
    const int64_t rounded = silent_ms - (silent_ms % 100);
    if (mic_silent_ms_.exchange(rounded, std::memory_order_acq_rel) != rounded) {
      AudioOwner::Instance().NoteMicSilence(rounded);
    }
  };
  // The mic gives nothing usable — `what`: "starved" (no PCM), "silent" (exact zeros) or "missing" (no device) — for
  // `quiet_ms`: reopen it, at most every kReopenMinGapMs. A reopen that brought nothing back escalates to an audio
  // rebuild; a rebuild that brought nothing back is told (capture_lost, I2).
  const auto ask_mic_repair = [&](const char* what, const int64_t quiet_ms, const bool voice, const int64_t now) {
    last_capture_starve_reopen_ms = now;
    // The last (re)open gave nothing at all.
    const bool reopen_gave_nothing = !pcm_since_open && reopens_without_pcm > 0;
    if (reopen_gave_nothing && reset_ran && !capture_lost_.load(std::memory_order_acquire)) {
      capture_lost_.store(true, std::memory_order_release);
      IoLog().warning << "capture lost: nothing even after the audio rebuild";
      logging::MetricsLine("device.audio_reset").Add("result", "no_capture").Emit();
    }
    if (reopen_gave_nothing && !reset_ran && !reset_disabled && Devices().CanResetAudio() &&
        (last_reset_miss_ms == 0 || now - last_reset_miss_ms >= kAudioResetRetryAfterMissMs)) {
      IoLog().info << "capture " << what << " " << quiet_ms << "ms after a reopen — rebuilding the audio devices";
      reset_wanted = true;
      return;
    }
    IoLog().info << "capture " << what << " " << quiet_ms << "ms — requesting reopen";
    reopen_requested_.store(true, std::memory_order_release);
    ++reopens_without_pcm;
    // I3: persistent voice-processing capture starvation (not just a starved SDL device) falls back to SDL for the
    // rest of this call after 3 reopens in a row.
    if (voice && ++vpio_starve_reopens >= CaptureStarvePolicy::kVoiceMaxReopens) {
      vpio_disabled_for_session_.store(true, std::memory_order_release);
      IoLog().info << "vpio capture starved 3x — using SDL for this call";
    }
  };
  // The session's reconciliation (AR006): asked once a second while the call's mic is wanted. It runs on the owner's
  // thread and this thread never waits for it; a route repair it finds comes back as route_repair_due_.
  int64_t last_reconcile_ms = 0;
  while (capture_running_.load()) {
    if (spec_.capture && !SkipOpen()) {
      if (const int64_t now = util::MonotonicNowMs(); now - last_reconcile_ms >= kReconcileEveryMs) {
        last_reconcile_ms = now;
        AudioSession::Reconcile(now, [due = route_repair_due_] { due->store(true, std::memory_order_release); });
      }
      // Around the devices like a speaker tap (the mic closed first); not over a route change already waiting.
      if (route_repair_due_->exchange(false, std::memory_order_acq_rel) &&
          RouteChangeState() == IMediaView::AudioRouteChange::None) {
        IoLog().info << "audio route repair queued (the OS has another route than the call's choice)";
        std::function<void()> repair = [] { AudioSession::RepairRoute(); };
        (void)RequestRouteChange(repair);
      }
    }
    // While the OS has the session (a phone call, or a route change that interrupted it) every open fails and drops
    // what is held: nothing opens until the interruption's end, whose handler asks for the reopen. Read once a frame:
    // the starve and silence rules below see the same answer.
    const bool os_has_session = AudioSession::IsInterrupted();
    if (!os_has_session) {
      reopen_deferred_logged = false;
    } else if (!reopen_deferred_logged && reopen_requested_.load(std::memory_order_acquire)) {
      reopen_deferred_logged = true;
      IoLog().info << "audio reopen deferred: the OS has the audio session";
    }
    if (!os_has_session && waiting_.load(std::memory_order_acquire)) {
      const int64_t now = util::MonotonicNowMs();
      if (now - last_audio_retry_ms >= kDeviceRetryPoll.count() && WaitedDevicesGrantable()) {
        last_audio_retry_ms = now;
        // All of it again (not just the missing half), so a duplex call can get its voice pair.
        pending.clear();
        IoLog().info << "audio devices free again — taking them";
        io_stage_.Set(MediaThreadStage::OpenDevices);
        const ReopeningScope reopening(reopening_);
        {
          std::lock_guard lock(mu_);
          CloseDevicesLocked();
        }
        if (auto audio = EnsureLeases(/*reopen=*/false); !audio) {
          PlatformLog("MediaEngine: audio devices: %s", audio.error().message.c_str());
        }
        opened();
      } else if (now - last_audio_retry_ms >= kDeviceRetryPoll.count()) {
        last_audio_retry_ms = now;
      }
    }
    if (route_state_.load(std::memory_order_acquire) == static_cast<int>(IMediaView::AudioRouteChange::Queued)) {
      pending.clear();
      io_stage_.Set(MediaThreadStage::OpenDevices);
      if (RunPendingRouteChange()) {
        opened();
      }
    }
    if (!os_has_session && reset_wanted) {
      reset_wanted = false;
      pending.clear();
      io_stage_.Set(MediaThreadStage::OpenDevices);
      // Only a rebuild that ran counts against the one per stretch without PCM; ones that did not run are capped.
      const ReopeningScope reopening(reopening_);
      const AudioResetResult result = ResetAndReacquire();
      if (result == AudioResetResult::Ok) {
        reset_ran = true;
        reset_ok_ms = util::MonotonicNowMs();
      } else if (result == AudioResetResult::Stuck || result == AudioResetResult::Unsupported ||
                 ++reset_misses >= kMaxAudioResetMisses) {
        // Never again in this call (a stuck rebuild: never again in this process, SdlAudioResetSupported).
        reset_disabled = true;
        capture_lost_.store(true, std::memory_order_release);
        IoLog().warning << "capture lost: no audio rebuild left to try (" << AudioResetResultName(result) << ")";
      } else {
        last_reset_miss_ms = util::MonotonicNowMs();
      }
      reopen_requested_.store(false, std::memory_order_release);
      opened();
      reopens_without_pcm = 1;
    }
    if (owner_reopen_asked_->exchange(false, std::memory_order_acq_rel)) {
      IoLog().info << "audio reopen: the audio owner repairs the session taken";
      RequestReopen(/*retry_voice=*/false);
    }
    if (pair_asked_->exchange(false, std::memory_order_acq_rel) && !(mic_lease_ && mic_lease_->IsVoiceDuplex())) {
      IoLog().info << "audio reopen: the audio owner asks for the voice pair again";
      RequestReopen(/*retry_voice=*/true);
    }
    if (!os_has_session && reopen_requested_.exchange(false, std::memory_order_acq_rel)) {
      // Android speakerphone / SoftMigrate can leave AudioRecord feeding zeros until reopen.
      // Android settle (Moto safety ramp) is the backend's ReopenSettle, on the device thread.
      pending.clear();
      IoLog().info << "reopening audio devices (speaker route / SoftMigrate)";
      io_stage_.Set(MediaThreadStage::OpenDevices);
      const ReopeningScope reopening(reopening_);
      const bool retry_voice = reopen_retry_voice_.exchange(false, std::memory_order_acq_rel);
      if (auto audio = EnsureLeases(/*reopen=*/true, retry_voice); !audio) {
        PlatformLog("MediaEngine: audio reopen failed: %s", audio.error().message.c_str());
      } else if (!capture_available_) {
        IoLog().info << "audio reopen — no capture device; sending silence";
      }
      // A reopen meant to bring voice processing back that did not get the pair (it failed, or the pair would not open
      // just then) keeps that intent for the next reopen; asking for one is left to the starvation path.
      if (retry_voice && !(mic_lease_ && mic_lease_->IsVoiceDuplex())) {
        reopen_retry_voice_.store(true, std::memory_order_release);
      }
      opened();
    }
    // The io thread is mic_lease_'s only writer while it runs: read it without mu_.
    bool device_changed = false;
    int64_t last_callback_ms = -1;
    const bool vpio_on = capture_available_ && mic_lease_ && mic_lease_->WithVoiceProcessing([&](IVoiceProcessing& vp) {
      device_changed = vp.TakeDeviceChanged();
      last_callback_ms = vp.LastCallbackMs();
    });
    if (device_changed) {
      PlatformLog("MediaEngine: default audio device changed — reopening voice processing");
      reopen_requested_.store(true, std::memory_order_release);
      continue;
    }
    // The session taken (DESIGN § The session taken): the call's devices do not run while nothing says the OS holds
    // the audio. A voice unit is judged by its callbacks' cadence, whatever its warm-up; a start refused on an inactive
    // session says so at once. Told to the audio owner, which repairs it; never judged while the OS has the session.
    const bool refused_inactive = std::exchange(start_refused_inactive_, false);
    if (spec_.capture && !os_has_session && !SkipOpen()) {
      std::optional<bool> stopped;
      if (refused_inactive) {
        stopped = true;
      } else if (vpio_on && watch_cadence && last_callback_ms >= 0) {
        const int64_t now = util::MonotonicNowMs();
        stopped = CaptureStarvePolicy::VoiceUnitStopped(
            now - capture_opened_ms,
            last_callback_ms > 0 ? std::optional<int64_t>(now - last_callback_ms) : std::nullopt);
      } else if (capture_available_ && !vpio_on && told_stopped == true) {
        stopped = false; // separate devices now: the unit's fact no longer stands (their starvation is the rule above)
      }
      if (stopped && stopped != told_stopped) {
        told_stopped = stopped;
        if (*stopped) {
          IoLog().warning << "the call's devices do not run (no callback from the voice unit, or a start refused on an "
                             "inactive session): telling the audio owner";
        }
        AudioOwner::Instance().NoteDevicesRunning(voip_claim_, !*stopped);
      }
    }
    if (!spec_.capture) {
      // Playback-only: this thread only owns the devices (open / reopen) — nothing to encode.
      client_.OnCaptureQuiet();
      std::this_thread::sleep_for(std::chrono::milliseconds(kFrameMs));
      continue;
    }
    CapturedAudio audio;
    audio.os_has_session = os_has_session;
    audio.voice = vpio_on;
    audio.pcm = pcm.data();
    if (!capture_available_) {
      // A mic of its own that opened to no device (a reopen refused in the background, A9; G6), with the permission
      // given: tried again like a starved one. Not while the OS has the session, nor for a mic another holder has
      // (the waiting path takes that one).
      const int64_t now = util::MonotonicNowMs();
      if (own_mic && mic_lease_ && !mic_lease_->HasDevice() && !os_has_session &&
          !reopen_requested_.load(std::memory_order_acquire) &&
          now - last_capture_starve_reopen_ms > CaptureStarvePolicy::kReopenMinGapMs &&
          AudioSession::RecordPermission() == MicPermission::Granted) {
        ask_mic_repair("missing", now - last_signal_ms, /*voice=*/false, now);
      }
      std::fill(pcm.begin(), pcm.end(), int16_t{0});
      audio.kind = CapturedAudio::Kind::NoDevice;
      const bool sent = client_.OnCaptured(audio);
      io_stage_.Set(MediaThreadStage::Sleep);
      // Pace silence TX to one Opus packet per its length; nothing sent: a frame's time.
      std::this_thread::sleep_for(std::chrono::milliseconds(sent ? kPacketMs : kFrameMs));
      continue;
    }
    int16_t chunk[kFrameSamples];
    io_stage_.Set(MediaThreadStage::ReadMic);
    const int got = mic_lease_->Read(chunk, static_cast<int>(sizeof(chunk)));
    if (got > 0) {
      const size_t samples = static_cast<size_t>(got) / sizeof(int16_t);
      pending.insert(pending.end(), chunk, chunk + samples);
      last_capture_pcm_ms = util::MonotonicNowMs();
      // A mic of its own giving exact zeros is not working (G5: after a route or mode change, A4 / A8; in the
      // background without the mic service, A9): its PCM is sent, but it counts as nothing arriving.
      const bool signal = !own_mic || std::any_of(chunk, chunk + samples, [](const int16_t v) { return v != 0; });
      if (signal) {
        last_signal_ms = last_capture_pcm_ms;
        if (!pcm_since_open) {
          pcm_since_open = true;
          if (reset_ok_ms > 0) {
            const int64_t ms = last_capture_pcm_ms - reset_ok_ms;
            IoLog().warning << "audio reset: capture back ms=" << ms;
            logging::MetricsLine("device.audio_reset").Add("result", "recovered").Add("ms", ms).Emit();
            reset_ok_ms = 0;
          }
          reopens_without_pcm = 0;
          reset_ran = false;
          capture_lost_.store(false, std::memory_order_release);
        }
        // Not on the first PCM after a reopen: a unit that starts and stalls again is still starving "in a row" —
        // otherwise the SDL fallback below never triggered.
        if (vpio_on && CaptureStarvePolicy::HealthyAfterOpen(last_capture_pcm_ms - capture_opened_ms)) {
          vpio_starve_reopens = 0;
        }
      } else if (!os_has_session &&
                 CaptureStarvePolicy::Silent(vpio_on, last_capture_pcm_ms - last_signal_ms, pcm_since_open,
                                             last_capture_pcm_ms - capture_opened_ms) &&
                 last_capture_pcm_ms - last_capture_starve_reopen_ms > CaptureStarvePolicy::kReopenMinGapMs) {
        ask_mic_repair("silent", last_capture_pcm_ms - last_signal_ms, vpio_on, last_capture_pcm_ms);
      }
      // The level: reported whenever it stays below the floor; repaired only when attributable (JudgeMicHealth).
      int peak = 0;
      for (size_t i = 0; i < samples; ++i) {
        peak = std::max(peak, std::abs(static_cast<int>(chunk[i])));
      }
      const int64_t now = last_capture_pcm_ms;
      const bool muted = client_.MicMuted();
      if (peak > kSilentPeak || muted || os_has_session) {
        below_floor_since_ms = 0;
        stretch_above_zero = false;
        if (peak > kSilentPeak) {
          level_signal_since_open = true;
          unchanged_level_repairs = 0;
        }
        report_silence(0);
      } else {
        if (below_floor_since_ms == 0) {
          below_floor_since_ms = now;
          disturbance_at_silence_ms = AudioOwner::Instance().LastDisturbanceMs();
        }
        stretch_above_zero = stretch_above_zero || peak > 0;
        const int64_t disturbance_ms = AudioOwner::Instance().LastDisturbanceMs();
        if (disturbance_ms != level_repairs_disturbance_ms) {
          level_repairs_disturbance_ms = disturbance_ms; // a new disturbance: repaired at once again
          unchanged_level_repairs = 0;
        }
        audio_owner::MicHealthInput input;
        input.below_floor_ms = now - below_floor_since_ms;
        input.muted = muted;
        input.interrupted = os_has_session;
        const AudioSession::AudioOutput output = AudioOwner::Instance().Read()->output;
        input.own_mic =
            own_mic && output != AudioSession::AudioOutput::Wired && output != AudioSession::AudioOutput::Bluetooth;
        input.voice_unit = vpio_on;
        input.signal_since_open = level_signal_since_open;
        // Against the disturbance known when the silence began: the step that repairs the route comes after it.
        input.silence_after_disturbance_ms = audio_owner::SilenceAfterDisturbance(
            below_floor_since_ms, disturbance_at_silence_ms, disturbance_ms, capture_opened_ms);
        input.unchanged_repairs = unchanged_level_repairs;
        const audio_owner::MicHealthVerdict verdict = audio_owner::JudgeMicHealth(input);
        report_silence(verdict.silent ? input.below_floor_ms : 0);
        // Exact zeros are G5's rule's (above); the level repairs what is above zero and below the floor.
        if (verdict.repair && stretch_above_zero &&
            now - last_capture_starve_reopen_ms > CaptureStarvePolicy::kReopenMinGapMs) {
          ++unchanged_level_repairs;
          ask_mic_repair("near-silent", input.below_floor_ms, vpio_on, now);
        }
      }
    }
    if (pending.size() >= static_cast<size_t>(kPacketSamples)) {
      audio.kind = CapturedAudio::Kind::Mic;
      audio.queued_samples = pending.size();
      std::copy_n(pending.begin(), kPacketSamples, pcm.begin());
      pending.erase(pending.begin(), pending.begin() + kPacketSamples);
      (void)client_.OnCaptured(audio);
      continue;
    }
    const int64_t now = util::MonotonicNowMs();
    // Wedged capture (got<=0 after AAudio disconnect) used to spin without TX — peers saw "Your mic isn't sending".
    // After ~500ms, encode silence and reopen (voice processing: only once it had time to warm up —
    // CaptureStarvePolicy).
    if (got <= 0 && (now - last_capture_pcm_ms) >= CaptureStarvePolicy::kSilenceAfterMs) {
      const int64_t reopen_after_ms = CaptureStarvePolicy::ReopenAfterMs(vpio_on, now - capture_opened_ms);
      // Interrupted (a phone call holds the mic): the starve is the OS's, not the device's — no reopen, and none
      // counted toward giving up voice processing; the interruption's end reopens.
      if (os_has_session) {
        last_capture_starve_reopen_ms = now;
      } else if (now - last_capture_pcm_ms >= reopen_after_ms &&
                 now - last_capture_starve_reopen_ms > CaptureStarvePolicy::kReopenMinGapMs) {
        ask_mic_repair("starved", now - last_capture_pcm_ms, vpio_on, now);
      }
      std::fill(pcm.begin(), pcm.end(), int16_t{0});
      audio.kind = CapturedAudio::Kind::Starved;
      // Encode / send silence so tx_alive stays true, paced to one packet per its length.
      if (client_.OnCaptured(audio)) {
        io_stage_.Set(MediaThreadStage::Sleep);
        std::this_thread::sleep_for(std::chrono::milliseconds(kPacketMs));
      }
      continue;
    }
    if (got <= 0) {
      client_.OnCaptureQuiet();
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  io_stage_.Set(MediaThreadStage::Exiting);
}

/**
 * Playout slots this tick, clocked from the speaker's queue: keep ~60 ms queued — a voice-processing unit pulls
 * device-sized chunks, so one chunk plus a frame there — and shed a slot above the high-water mark. Under mu_.
 */
int AudioIo::PlayoutSlotsLocked(AudioDeviceLease& out) {
  size_t render_chunk = 0;
  const bool voice = out.WithVoiceProcessing([&](IVoiceProcessing& vp) { render_chunk = vp.RenderChunkBytes(); });
  const int queued = out.Queued();
  const int target = voice ? std::max(kPlayoutTargetQueuedBytes, static_cast<int>(render_chunk) + kFrameBytes)
                           : kPlayoutTargetQueuedBytes;
  const int high_water = target + (kPlayoutHighWaterBytes - kPlayoutTargetQueuedBytes);
  if (queued < 0) {
    return 1; // errored device: keep one frame per tick so buffers keep draining
  }
  if (queued > high_water) {
    return 0; // device is ahead: let it drain this tick
  }
  const int deficit = target - queued;
  return deficit <= 0 ? 0 : std::min(kPlayoutMaxSlotsPerTick, (deficit + kFrameBytes - 1) / kFrameBytes);
}

void AudioIo::RunPlayout() {
  SetMediaThreadName("pp.playout");
  std::vector<int16_t> frames(static_cast<size_t>(kFrameSamples) * kPlayoutMaxSlotsPerTick, 0);
  // Diagnostics: longest gap between playout wake-ups, logged with voice-processing stats.
  auto last_tick = std::chrono::steady_clock::now();
  auto last_diag = last_tick;
  int64_t tick_gap_max_ms = 0;
  while (playout_running_.load(std::memory_order_relaxed)) {
    const auto t0 = std::chrono::steady_clock::now();
    tick_gap_max_ms = std::max<int64_t>(tick_gap_max_ms,
                                        std::chrono::duration_cast<std::chrono::milliseconds>(t0 - last_tick).count());
    last_tick = t0;
    int slots = 1;
    bool has_output = false;
    bool voice_out = false;
    {
      std::lock_guard lock(mu_);
      AudioDeviceLease* out = speaker_lease_ && speaker_lease_->HasDevice() ? speaker_lease_.get() : nullptr;
      if (t0 - last_diag >= std::chrono::seconds(2)) {
        last_diag = t0;
        if (out) {
          const int queued = out->Queued();
          (void)out->WithVoiceProcessing([&](IVoiceProcessing& vp) {
            PlatformLog("MediaEngine: vpio_diag tick_gap_max_ms=%lld queued_bytes=%d %s",
                        static_cast<long long>(tick_gap_max_ms), queued, vp.TakeDiag().c_str());
          });
        }
        tick_gap_max_ms = 0;
      }
      has_output = out != nullptr;
      slots = out ? PlayoutSlotsLocked(*out) : 1;
      voice_out = out && out->WithVoiceProcessing([&](IVoiceProcessing& vp) {
        vpio_underruns_live_.store(vp.PlayoutUnderruns(), std::memory_order_release);
      });
    }
    const int mixed = client_.MixPlayout(slots, has_output, voice_out, frames.data());
    if (mixed > 0) {
      std::lock_guard lock(mu_);
      if (speaker_lease_ && speaker_lease_->HasDevice()) {
        for (int s = 0; s < mixed; ++s) {
          // A silent frame keeps the device clock fed while every stream primes.
          (void)speaker_lease_->Write(frames.data() + static_cast<ptrdiff_t>(s) * kFrameSamples, kFrameBytes);
        }
      }
    }
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    const auto period = std::chrono::milliseconds(kFrameMs);
    playout_stage_.Set(MediaThreadStage::Sleep);
    if (elapsed < period) {
      std::this_thread::sleep_for(period - elapsed);
    }
  }
  playout_stage_.Set(MediaThreadStage::Exiting);
}

} // namespace pp::media
