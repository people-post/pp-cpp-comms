#include "media/AudioOwner.h"

#include "common/Logger.h"
#include "common/Utilities.h"
#include "media/AudioSessionPlatform.h"
#include "media/AutoreleasePool.h"
#include "media/MediaThreadName.h"
#include "media/SdlSessionHint.h"

#include <algorithm>
#include <cassert>
#include <condition_variable>
#include <deque>
#include <map>
#include <thread>
#include <utility>
#include "media/types/Names.h"

namespace pp::media {

namespace {

logging::Logger& OwnerLog() {
  static logging::Logger log = logging::getLogger("AudioOwner");
  return log;
}

} // namespace

/**
 * A serial thread: steps run one at a time, in the order posted. Each step has a sequence number; a waiter waits for its
 * step's number to be done (the steps finish in order, so "done" is one counter). A timed step joins the order when it
 * is due.
 */
struct AudioOwner::Queue {
  using Clock = std::chrono::steady_clock;

  mutable std::mutex mu;
  mutable std::condition_variable work_cv;
  mutable std::condition_variable done_cv;
  std::deque<std::pair<uint64_t, std::function<void()>>> steps;
  std::multimap<Clock::time_point, std::function<void()>> timed;
  uint64_t posted = 0;
  uint64_t done = 0;
  bool running = false;
  std::thread::id thread_id;
  std::thread thread;

  explicit Queue(const char* name) {
    thread = std::thread([this, name] { Run(name); });
    std::lock_guard lock(mu);
    thread_id = thread.get_id();
    thread.detach(); // the owner lives for the process (Instance)
  }

  uint64_t Post(std::function<void()> fn) {
    std::lock_guard lock(mu);
    const uint64_t seq = ++posted;
    steps.emplace_back(seq, std::move(fn));
    work_cv.notify_one();
    return seq;
  }

  void PostAt(const Clock::time_point at, std::function<void()> fn) {
    std::lock_guard lock(mu);
    timed.emplace(at, std::move(fn));
    work_cv.notify_one();
  }

  void Run(const char* name) {
    SetMediaThreadName(name);
    std::unique_lock lock(mu);
    for (;;) {
      // Timed steps that are due join the order.
      const auto now = Clock::now();
      while (!timed.empty() && timed.begin()->first <= now) {
        steps.emplace_back(++posted, std::move(timed.begin()->second));
        timed.erase(timed.begin());
      }
      if (steps.empty()) {
        if (timed.empty()) {
          work_cv.wait(lock);
        } else {
          work_cv.wait_until(lock, timed.begin()->first);
        }
        continue;
      }
      auto [seq, fn] = std::move(steps.front());
      steps.pop_front();
      running = true;
      lock.unlock();
      {
        const AutoreleasePoolScope pool; // the OS session's calls autorelease on this thread
        fn();
      }
      lock.lock();
      running = false;
      done = seq;
      done_cv.notify_all();
    }
  }

  bool Idle(const std::chrono::milliseconds horizon) const {
    std::lock_guard lock(mu);
    return steps.empty() && !running && (timed.empty() || timed.begin()->first > Clock::now() + horizon);
  }
};

AudioOwner& AudioOwner::Instance() {
  // Never destroyed: its thread serves the session for the process's life, and a claim dropped at exit still reaches it.
  static AudioOwner* const owner = new AudioOwner();
  return *owner;
}

AudioOwner::AudioOwner() {
  Publish(); // the first read finds the platform's state; the threads are not running yet
  queue_ = std::make_unique<Queue>("pp-audio-owner");
  worker_ = std::make_unique<Queue>("pp-audio-devices");
  // The OS gave the audio back (or the owner's hold ended): the walk goes on from there.
  (void)AudioSession::AddInterruptionEndedHandler([this] {
    NoteDisturbance();
    Enqueue([this] {
      Walk();
      Publish();
    });
  });
}

uint64_t AudioOwner::Enqueue(std::function<void()> fn) {
  return queue_->Post(std::move(fn));
}

void AudioOwner::EnqueueAfter(const std::chrono::milliseconds delay, std::function<void()> fn) {
  queue_->PostAt(Clock::now() + delay, std::move(fn));
}

void AudioOwner::WaitFor(const uint64_t seq) const {
  if (OnOwnerThread()) {
    return; // a step posted from a step runs after it: waiting here would never end
  }
  std::unique_lock lock(queue_->mu);
  queue_->done_cv.wait(lock, [this, seq] { return queue_->done >= seq; });
}

void AudioOwner::RunAndWait(std::function<void()> fn) {
  if (OnOwnerThread()) {
    fn();
    return;
  }
  WaitFor(Enqueue(std::move(fn)));
}

bool AudioOwner::OnOwnerThread() const {
  std::lock_guard lock(queue_->mu);
  return std::this_thread::get_id() == queue_->thread_id;
}

bool AudioOwner::Idle() const {
  return queue_->Idle(kIdleHorizon) && worker_->Idle(kIdleHorizon);
}

// The platforms' lane (ao6).

AudioOwner::Lane::Lane() : open_(std::make_shared<std::atomic<bool>>(true)) {}

AudioOwner::Lane::~Lane() {
  Close();
}

std::function<void()> AudioOwner::Lane::Guarded(std::function<void()> fn) const {
  return [open = open_, fn = std::move(fn)] {
    if (open->load(std::memory_order_acquire)) {
      fn();
    }
  };
}

void AudioOwner::Lane::Post(std::function<void()> fn) const {
  (void)Instance().Enqueue(Guarded(std::move(fn)));
}

void AudioOwner::Lane::PostAfter(const std::chrono::milliseconds delay, std::function<void()> fn) const {
  Instance().EnqueueAfter(delay, Guarded(std::move(fn)));
}

void AudioOwner::Lane::RunAndWait(std::function<void()> fn) const {
  Instance().RunAndWait(Guarded(std::move(fn)));
}

void AudioOwner::Lane::Close() {
  if (!open_->load(std::memory_order_acquire)) {
    return;
  }
  // On the owner's thread, after the step running now (or within it, when that step closes the lane).
  Instance().RunAndWait([open = open_] { open->store(false, std::memory_order_release); });
}

namespace {

std::atomic<uint64_t> g_off_thread_changes{0};

} // namespace

void AudioOwner::NoteSessionChange(const char* what) {
  if (Instance().OnOwnerThread()) {
    return;
  }
  const uint64_t n = g_off_thread_changes.fetch_add(1, std::memory_order_relaxed) + 1;
  OwnerLog().warning << "audio session changed off the owner's thread: " << what << " (" << n << ")";
  assert(false && "an audio session change off the audio owner's thread (AR015, ao6)");
}

uint64_t AudioOwner::OffThreadSessionChanges() {
  return g_off_thread_changes.load(std::memory_order_relaxed);
}

void AudioOwner::ResetOffThreadSessionChangesForTest() {
  g_off_thread_changes.store(0, std::memory_order_relaxed);
}

namespace {

bool HoldsLiveSession(const AudioOwner::ClaimKind kind) {
  return kind == AudioOwner::ClaimKind::Call || kind == AudioOwner::ClaimKind::Ringback;
}

/** The settings no target has: what the owner observes before it knows (a re-apply), so the walk sets them again. */
audio_owner::SessionShape UnknownShape() {
  audio_owner::SessionShape shape;
  shape.category = audio_owner::SessionCategory::PlayAndRecord;
  shape.mode = audio_owner::SessionMode::VoiceChat;
  shape.mixes_with_others = true;
  shape.ducks_others = true;
  shape.speaker_by_default = true;
  return shape;
}

bool IsLive(const audio_owner::SessionShape& shape) {
  return shape.category == audio_owner::SessionCategory::PlayAndRecord &&
         shape.mode == audio_owner::SessionMode::VoiceChat;
}

const char* OutputWord(const AudioSession::AudioOutput output) {
  switch (output) {
    case AudioSession::AudioOutput::Earpiece:
      return "earpiece";
    case AudioSession::AudioOutput::Speaker:
      return "speaker";
    case AudioSession::AudioOutput::Wired:
      return "wired";
    case AudioSession::AudioOutput::Bluetooth:
      return "bluetooth";
    case AudioSession::AudioOutput::Other:
      return "other";
    case AudioSession::AudioOutput::Unknown:
      break;
  }
  return "unknown";
}

} // namespace

// The claims: each change walks the target (Walk).

void AudioOwner::ServeLocked(const ClaimRecord& claim) {
  if (HoldsLiveSession(claim.kind)) {
    // A new live claim applies the session again, as each did before (an SDL device may have rewritten it).
    applied_.reset();
  }
  Walk();
}

void AudioOwner::AddLocked(ClaimRecord record) {
  if (claims_.empty()) {
    HoldSdlSessionHint(true); // the session is the owner's while it holds a claim (SdlSessionHint.h)
  }
  claims_.push_back(record);
  if (record.kind == ClaimKind::EndTone) {
    // The end tone waits for the call's devices to close, at most kEndToneWait (DESIGN § Closing).
    EnqueueAfter(kEndToneWait, [this, id = record.id] {
      if (std::any_of(claims_.begin(), claims_.end(), [](const ClaimRecord& c) { return c.kind == ClaimKind::Call; }) &&
          std::any_of(claims_.begin(), claims_.end(), [id](const ClaimRecord& c) { return c.id == id; })) {
        OwnerLog().warning << "end tone dropped: the call's devices did not close within " << kEndToneWait.count()
                           << " ms";
        ReleaseLocked(id);
        Publish();
      }
    });
  }
  ServeLocked(record);
}

void AudioOwner::ReleaseLocked(const uint64_t id) {
  const auto it = std::find_if(claims_.begin(), claims_.end(), [id](const ClaimRecord& c) { return c.id == id; });
  if (it == claims_.end()) {
    return;
  }
  const ClaimKind kind = it->kind;
  claims_.erase(it);
  if (call_devices_.claim == id) {
    call_devices_ = CallDevices{};
  }
  if (owner_hold_ &&
      !std::any_of(claims_.begin(), claims_.end(), [](const ClaimRecord& c) { return c.kind == ClaimKind::Call; })) {
    EndOwnerHold(/*cleared=*/true); // nobody is on hold any more
  }
  Walk();
  if (HoldsLiveSession(kind) && !HasLiveClaim()) {
    // A call's capture set them (AudioIo); the next one sets them again.
    CurrentAudioSessionPlatform().ClearCaptureAudioHints();
  }
  if (claims_.empty()) {
    HoldSdlSessionHint(false); // after the walk's deactivation: no claim, no opinion on the session
  }
}

AudioOwner::Claim AudioOwner::Post(const ClaimKind kind, std::string holder, const std::optional<ClipUse> clip) {
  ClaimRecord record{.id = ++next_claim_id_, .kind = kind, .holder = std::move(holder), .clip = clip};
  const uint64_t id = record.id;
  const uint64_t seq = Enqueue([this, record = std::move(record)] {
    AddLocked(record);
    Publish();
  });
  return Claim(id, seq);
}

void AudioOwner::Reapply(Claim& claim) {
  if (!claim) {
    return;
  }
  claim.posted_ = Enqueue([this, id = claim.id_] {
    const auto it = std::find_if(claims_.begin(), claims_.end(), [id](const ClaimRecord& c) { return c.id == id; });
    if (it != claims_.end()) {
      ServeLocked(*it);
      Publish();
    }
  });
}

uint64_t AudioOwner::TakeAndWait(const ClaimKind kind, std::string holder, const std::optional<ClipUse> clip) {
  ClaimRecord record{.id = ++next_claim_id_, .kind = kind, .holder = std::move(holder), .clip = clip};
  const uint64_t id = record.id;
  RunAndWait([this, record = std::move(record)] {
    AddLocked(record);
    Publish();
  });
  return id;
}

void AudioOwner::ReleaseAndWait(const uint64_t id) {
  RunAndWait([this, id] {
    ReleaseLocked(id);
    Publish();
  });
}

void AudioOwner::ReapplyVoipAndWait() {
  RunAndWait([this] {
    if (!HasLiveClaim()) {
      return;
    }
    applied_.reset();
    Walk();
    Publish();
  });
}

// The ring's and the clips' AudioSession functions are not paired the way a handle is (a release with nothing taken, a
// second activation): the owner keeps one claim of each.

void AudioOwner::RingAndWait(const bool on) {
  RunAndWait([this, on] {
    std::erase_if(claims_, [this](const ClaimRecord& c) { return c.id == ring_claim_; });
    ring_claim_ = 0;
    if (on) {
      ring_claim_ = ++next_claim_id_;
      claims_.push_back(ClaimRecord{.id = ring_claim_, .kind = ClaimKind::Ring, .holder = "ring", .clip = {}});
    }
    Walk();
    Publish();
  });
}

void AudioOwner::ClipAndWait(const std::optional<ClipUse> use) {
  RunAndWait([this, use] {
    std::erase_if(claims_, [this](const ClaimRecord& c) { return c.id == clip_claim_; });
    clip_claim_ = 0;
    if (use) {
      clip_claim_ = ++next_claim_id_;
      claims_.push_back(ClaimRecord{.id = clip_claim_, .kind = ClaimKind::Clip, .holder = "clip", .clip = use});
    }
    Walk();
    Publish();
  });
}

bool AudioOwner::HasLiveClaim() const {
  return std::any_of(claims_.begin(), claims_.end(), [](const ClaimRecord& c) { return HoldsLiveSession(c.kind); });
}

// The walk (DESIGN § Reconciliation: ordered steps toward the target). The target is the pure function's of the claims
// and the facts; the owner observes what its own steps left (AR006: an OS change it did not make arrives as a notice, a
// fact, or the reconciliation's repair) and takes the next step until the OS has the target or a step stops it.

audio_owner::Claims AudioOwner::ClaimsNow() const {
  audio_owner::Claims claims;
  for (const ClaimRecord& claim : claims_) {
    switch (claim.kind) {
      case ClaimKind::Call:
        claims.call = true;
        break;
      case ClaimKind::Ringback:
        claims.ringback = true;
        break;
      case ClaimKind::EndTone:
        claims.end_tone = true;
        break;
      case ClaimKind::Ring:
        claims.ring = true;
        break;
      case ClaimKind::Clip:
        claims.clip = claim.clip.value_or(ClipUse::Play);
        break;
    }
  }
  // The person's choice; without one the earpiece (the session's default, which the call applies as before).
  claims.output_choice = output_choice_.load() == 2 ? Output::Speaker : Output::Earpiece;
  return claims;
}

bool AudioOwner::SystemCallUp(const Clock::time_point now) const {
  if (!told_ || *told_ == SystemCallKind::CallsOwn) {
    return false;
  }
  return *told_ != SystemCallKind::EndsAtOnce || now - told_at_ < kEndsAtOnceBound;
}

audio_owner::Facts AudioOwner::ReadFacts(const Clock::time_point now) {
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  audio_owner::Facts facts;
  // The owner's own hold is not the OS's: the OS holds the audio when it said so (or a refusal holds the call).
  facts.interrupted = AudioSession::IsInterrupted() && !owner_hold_;
  if (platform.SystemManaged()) {
    facts.system_call = SystemCallKind::CallsOwn; // the session is the system call's own (O2): no wait
  } else if (SystemCallUp(now)) {
    facts.system_call = told_;
  }
  facts.outputs = platform.Outputs();
  facts.has_voice_unit = call_devices_.has_voice_unit && !call_devices_.voice_disabled;
  facts.served = served_;
  facts.session_active = applied_ && applied_->active;
  return facts;
}

audio_owner::Observed AudioOwner::ObservedNow(const audio_owner::Target& target) const {
  audio_owner::Observed observed;
  observed.streams_open = streams_open_;
  observed.session = applied_.value_or(UnknownShape());
  // The claimants open their own devices once their claim is served; the Call's are observed by its report. The one
  // device step the owner takes is the fallback's mismatch: separate devices where the voice pair is the target.
  observed.devices = target.devices.value_or(DeviceSet::None);
  if (target.devices == DeviceSet::VoicePair && call_devices_.claim != 0 && !call_devices_.asked &&
      call_devices_.devices == DeviceSet::Separate) {
    observed.devices = DeviceSet::Separate;
  }
  observed.output = applied_output_;
  // The session taken (DESIGN § The session taken): the served call's devices do not run, by effect. The session reads
  // inactive until the repair's activation, then the devices closed until the repair's reopen was asked for.
  if (call_devices_.stopped_since_ms != 0 && served_ == ClaimKind::Call && target.plays == ClaimKind::Call) {
    if (!call_devices_.reactivated) {
      observed.session.active = false;
    }
    if (!call_devices_.reopen_asked && target.devices) {
      observed.devices = DeviceSet::None;
    }
  }
  return observed;
}

void AudioOwner::Walk() {
  if (priority_since_) {
    if (!HasLiveClaim() || !AudioSession::IsInterrupted()) {
      if (HasLiveClaim()) {
        OwnerLog().info
            << "session back after a refusal for priority waited_ms="
            << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - *priority_since_).count();
      }
      priority_since_.reset(); // the platform's resume took it back, or nobody wants it
    } else {
      LetGoForPriority(Clock::now()); // the system call ended since the refusal, or its bound passed
    }
  }
  constexpr int kMaxSteps = 16; // a walk is a handful of steps; a loop past this is a bug, logged
  for (int taken = 0; taken < kMaxSteps; ++taken) {
    const Clock::time_point now = Clock::now();
    const audio_owner::Target target = DecideAudioTarget(ClaimsNow(), ReadFacts(now));
    HoldForWait(target);
    const audio_owner::Step step = NextStep(target, ObservedNow(target));
    if (step.kind == audio_owner::StepKind::None) {
      if (target.plays && target.wait == WaitReason::None) {
        served_ = target.plays;
        if (std::find(streams_open_.begin(), streams_open_.end(), *target.plays) == streams_open_.end()) {
          streams_open_.push_back(*target.plays);
        }
      }
      return;
    }
    if (!TakeStep(step, target)) {
      return;
    }
  }
  OwnerLog().warning << "walk stopped after " << kMaxSteps << " steps without reaching the target";
}

bool AudioOwner::TakeStep(const audio_owner::Step& step, const audio_owner::Target& target) {
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  switch (step.kind) {
    case audio_owner::StepKind::None:
      return false;
    case audio_owner::StepKind::CloseStream:
      // The claimant closes its own stream; the owner stops counting it as served.
      std::erase(streams_open_, *step.stream);
      if (served_ == step.stream) {
        served_.reset();
      }
      return true;
    case audio_owner::StepKind::SetCategory: {
      const SessionStepResult result = platform.SetSessionCategory(*target.session);
      const bool was_active = applied_ && applied_->active;
      applied_ = *target.session;
      applied_->active = was_active && !result.renew_activation;
      applied_output_ = Output::Unknown;
      NoteDisturbance();
      return true;
    }
    case audio_owner::StepKind::Activate: {
      const SessionStepResult result = platform.ActivateSession(*target.session);
      // Active also when it failed: the platform holds the call as an interruption (the retry chain), as before.
      applied_ = *target.session;
      applied_output_ = Output::Unknown;
      NoteDisturbance();
      if (call_devices_.stopped_since_ms != 0 && !call_devices_.reactivated) {
        call_devices_.reactivated = true; // the session taken's repair: its devices reopen next
        OwnerLog().info << "session taken: activated again " << (result.ok ? "ok" : "refused");
      }
      if (result.ok) {
        OnActivated();
      } else {
        // The platform's hold (a refusal starts the call held, and its resume tries again) replaces the owner's.
        EndOwnerHold(/*cleared=*/false);
        if (result.priority && IsLive(*target.session)) {
          if (!priority_since_) {
            priority_since_ = Clock::now();
            OwnerLog().info << "call's activation refused for priority: the session is tried again at short steps";
          }
          LetGoForPriority(Clock::now());
        }
      }
      return true;
    }
    case audio_owner::StepKind::OpenDevices:
      if (call_devices_.stopped_since_ms != 0 && !call_devices_.reopen_asked) {
        // The session taken's repair, after its activation: the claimant reopens its devices.
        call_devices_.reopen_asked = true;
        OwnerLog().info << "session taken: the call's devices reopen";
        if (call_devices_.reopen) {
          worker_->Post([reopen = call_devices_.reopen] { reopen(); });
        }
        return true;
      }
      AskForVoicePair();
      return true;
    case audio_owner::StepKind::CloseDevices:
      return false; // the claimants close their own (a dropped claim's devices go with it)
    case audio_owner::StepKind::ApplyOutput:
      platform.ApplySessionOutput(*target.output);
      applied_output_ = *target.output;
      return true;
    case audio_owner::StepKind::Deactivate:
      platform.DeactivateSession();
      applied_.reset(); // inactive, its category whatever the OS kept: the next target sets its own
      applied_output_ = Output::Unknown;
      served_.reset();
      streams_open_.clear();
      priority_since_.reset();
      if (owner_hold_) {
        EndOwnerHold(/*cleared=*/true);
      }
      return true;
  }
  return false;
}

/** A system call that is up holds a Call claim not served yet: on hold, and it says why (I2). */
void AudioOwner::HoldForWait(const audio_owner::Target& target) {
  if (target.wait != WaitReason::SystemCall || owner_hold_ ||
      std::none_of(claims_.begin(), claims_.end(), [](const ClaimRecord& c) { return c.kind == ClaimKind::Call; })) {
    return;
  }
  owner_hold_ = true;
  OwnerLog().info << "call on hold: a system call is up (nothing activated until it ends)";
  AudioSession::NotifyInterruptionBegan();
  if (told_ == SystemCallKind::EndsAtOnce) {
    // Its bound: past it the owner goes on as if it ended.
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(kEndsAtOnceBound - (Clock::now() - told_at_));
    EnqueueAfter(std::max(left, std::chrono::milliseconds(0)) + std::chrono::milliseconds(5), [this] {
      Walk();
      Publish();
    });
  }
}

void AudioOwner::EndOwnerHold(const bool cleared) {
  if (!owner_hold_) {
    return;
  }
  owner_hold_ = false;
  if (cleared) {
    AudioSession::ClearInterruption();
  }
}

void AudioOwner::OnActivated() {
  if (priority_since_) {
    OwnerLog().info << "activation taken after a refusal for priority waited_ms="
                    << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - *priority_since_).count();
  }
  // Whatever blocked the voice pair (the refusal, the wait) is over: the fallback's mismatch is retried at once. Only
  // then: a reopen's re-apply activates too, and the pair it asks for must not undo the backoff (an ask at speed).
  if (priority_since_ || owner_hold_) {
    ResetPairBackoff();
  }
  priority_since_.reset();
  if (owner_hold_) {
    owner_hold_ = false;
    AudioSession::NotifyInterruptionEnded(); // the call's devices reopen (its handlers)
  }
}

/**
 * The call's activation was refused for priority (R14). Our own ring's activation still standing is let go at once,
 * once no system call is known up (AR015's point 4 as amended, DESIGN § The system call): a mixable activation of ours
 * keeps the session from being made non-mixable. The platform tries the session again (iOS: the resume's retries, at
 * short steps first); each walk looks again until the session is back.
 */
void AudioOwner::LetGoForPriority(const Clock::time_point now) {
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  if (platform.OwnMixableActivationStands() && !SystemCallUp(now)) {
    (void)platform.LetGoOwnMixableActivation();
  }
}

/** The fallback's mismatch: the voice pair is asked for again, at once after what blocked it ended, then with backoff. */
void AudioOwner::AskForVoicePair() {
  // Asked (or waiting out the backoff) until the timer below: a report meanwhile is no mismatch, so a walk never loops
  // on a step it cannot take.
  call_devices_.asked = true;
  if (!call_devices_.retry_pair) {
    return;
  }
  const Clock::time_point now = Clock::now();
  const uint64_t gen = ++pair_ask_gen_;
  if (now < next_pair_ask_) {
    EnqueueAfter(std::chrono::ceil<std::chrono::milliseconds>(next_pair_ask_ - now),
                 [this, gen] { PairBackoffOver(gen); });
    return;
  }
  OwnerLog().info << "separate devices where the voice pair is the target: asking for the pair again (backoff "
                  << pair_backoff_.count() << " ms)";
  next_pair_ask_ = now + pair_backoff_;
  const std::chrono::milliseconds wait = pair_backoff_;
  pair_backoff_ = std::min(pair_backoff_ * 2, kPairRetryCap);
  worker_->Post([retry = call_devices_.retry_pair] { retry(); });
  // Asked once per backoff step: past it, a report still separate is a mismatch again.
  EnqueueAfter(wait, [this, gen] { PairBackoffOver(gen); });
}

void AudioOwner::PairBackoffOver(const uint64_t gen) {
  if (gen != pair_ask_gen_ || !call_devices_.asked) {
    return; // a later ask, or a new call, owns the timer
  }
  call_devices_.asked = false;
  Walk();
}

/** The voice pair may be asked for at once: what blocked it ended, or a new call reports. */
void AudioOwner::ResetPairBackoff() {
  ++pair_ask_gen_;
  call_devices_.asked = false;
  next_pair_ask_ = Clock::time_point{};
  pair_backoff_ = kPairRetryFirst;
}

void AudioOwner::ReportDevices(const Claim& claim, const DeviceSet devices, const bool has_voice_unit,
                               const bool voice_disabled, std::function<void()> retry_pair,
                               std::function<void()> reopen) {
  if (!claim) {
    return;
  }
  Enqueue([this, id = claim.Id(), devices, has_voice_unit, voice_disabled, retry = std::move(retry_pair),
           reopen = std::move(reopen)]() mutable {
    if (std::none_of(claims_.begin(), claims_.end(), [id](const ClaimRecord& c) { return c.id == id; })) {
      return; // taken back meanwhile
    }
    if (call_devices_.claim != id) {
      ResetPairBackoff(); // a new call's fallback is asked about at once
    }
    call_devices_.claim = id;
    call_devices_.devices = devices;
    call_devices_.has_voice_unit = has_voice_unit;
    call_devices_.voice_disabled = voice_disabled;
    call_devices_.retry_pair = std::move(retry);
    call_devices_.reopen = std::move(reopen);
    Walk();
  });
}

void AudioOwner::NoteDevicesRunning(const Claim& claim, const bool running) {
  if (!claim) {
    return;
  }
  Enqueue([this, id = claim.Id(), running] {
    if (call_devices_.claim != id) {
      return; // not the call whose devices were reported (taken back meanwhile)
    }
    const int64_t now = util::MonotonicNowMs();
    if (running) {
      if (call_devices_.stopped_since_ms == 0) {
        return;
      }
      OwnerLog().info << "session taken: the call's devices run again after " << now - call_devices_.stopped_since_ms
                      << " ms";
      call_devices_.stopped_since_ms = 0;
      call_devices_.reactivated = false;
      call_devices_.reopen_asked = false;
      Publish();
      return;
    }
    if (call_devices_.stopped_since_ms == 0) {
      call_devices_.stopped_since_ms = now;
      OwnerLog().warning << "session taken: the call is served and its devices do not run (the session was taken "
                            "from us): repairing from the activation";
    } else {
      OwnerLog().warning << "session taken: the devices still do not run after the repair; repairing again";
    }
    NoteDisturbance();
    Publish();
    RepairSessionTaken();
  });
}

void AudioOwner::RepairSessionTaken() {
  if (call_devices_.stopped_since_ms == 0) {
    return; // the devices run again
  }
  const Clock::time_point now = Clock::now();
  if (now < next_taken_repair_) {
    if (!taken_repair_queued_) {
      taken_repair_queued_ = true;
      EnqueueAfter(std::chrono::ceil<std::chrono::milliseconds>(next_taken_repair_ - now), [this] {
        taken_repair_queued_ = false;
        RepairSessionTaken();
      });
    }
    return;
  }
  next_taken_repair_ = now + kTakenRepairGap;
  call_devices_.reactivated = false;
  call_devices_.reopen_asked = false;
  Walk();
  Publish();
}

void AudioOwner::NoteSystemCall(const SystemCallKind kind) {
  Enqueue([this, kind] {
    told_ = kind;
    told_at_ = Clock::now();
    OwnerLog().info << "system call up (told): "
                    << (kind == SystemCallKind::EndsAtOnce     ? "ends_at_once"
                        : kind == SystemCallKind::ShownPending ? "shown_pending"
                                                               : "calls_own");
    Walk();
    Publish();
  });
}

void AudioOwner::PrepareSystemCallSession() {
  Enqueue([this] {
    // The Call target's settings, as its claim would have them now: the person's output choice, the device's outputs.
    audio_owner::Claims call_only;
    call_only.call = true;
    call_only.output_choice = ClaimsNow().output_choice;
    audio_owner::Facts facts = ReadFacts(Clock::now());
    facts.interrupted = false;
    facts.system_call.reset();
    facts.served.reset();
    const audio_owner::Target target = DecideAudioTarget(call_only, facts);
    if (!target.session) {
      return;
    }
    audio_owner::SessionShape settings = *target.session;
    settings.active = false;
    if (applied_ && applied_->active) {
      OwnerLog().info << "system call's session: active already ("
                      << (served_ ? audio_owner::ClaimKindName(*served_) : "nothing served")
                      << "), left to the claims' steps";
      return;
    }
    if (applied_ && *applied_ == settings) {
      return; // shaped for the call already
    }
    CurrentAudioSessionPlatform().SetSessionCategory(settings);
    applied_ = settings; // set, not active: the system's activation (or the call's own step) activates it
    applied_output_ = Output::Unknown;
    OwnerLog().info << "system call's session: shaped for the call ahead of its activation";
    Publish();
  });
}

void AudioOwner::NoteSystemCallEnded() {
  Enqueue([this] {
    if (told_) {
      OwnerLog().info << "system call ended (told)";
    }
    told_.reset();
    Walk();
    Publish();
  });
}

namespace {

int ChoiceCode(const std::optional<AudioSession::AudioOutput> choice) {
  return !choice ? 0 : (*choice == AudioSession::AudioOutput::Speaker ? 2 : 1);
}

} // namespace

/**
 * On the owner's thread: the person's choice is applied, also when the owner's steps left that output already: the OS
 * may have moved the route since (CallKit's late activation, R13), and a tap is how the person says so.
 */
void AudioOwner::ApplyOutputChoice(const std::optional<Output> choice) {
  OwnerLog().info << "output choice " << (choice ? OutputWord(*choice) : "none");
  applied_output_ = Output::Unknown;
  Walk();
  Publish();
}

void AudioOwner::SetOutputChoice(const std::optional<Output> choice) {
  output_choice_.store(ChoiceCode(choice));
  NoteSpeakerChoice();
  Enqueue([this, choice] { ApplyOutputChoice(choice); });
}

void AudioOwner::SetOutputChoiceAndWait(const std::optional<Output> choice) {
  output_choice_.store(ChoiceCode(choice));
  NoteSpeakerChoice();
  RunAndWait([this, choice] { ApplyOutputChoice(choice); });
}

void AudioOwner::NoteMicSilence(const int64_t silent_ms) {
  if (mic_silent_ms_.exchange(silent_ms) == silent_ms) {
    return;
  }
  std::lock_guard lock(snapshot_mu_);
  auto next = std::make_shared<Published>(*snapshot_);
  next->version = snapshot_->version + 1;
  next->mic_silent_ms = silent_ms;
  snapshot_ = std::move(next);
}

void AudioOwner::NoteDisturbance() {
  last_disturbance_ms_.store(util::MonotonicNowMs(), std::memory_order_release);
}

// What is published. Read on any thread under a lock held only to copy the pointer; written on the owner's thread
// (and once by the constructor, and by NoteSpeakerChoice and NoteMicSilence, which read no OS).

std::shared_ptr<const AudioOwner::Published> AudioOwner::Read() const {
  std::lock_guard lock(snapshot_mu_);
  return snapshot_;
}

std::vector<std::string> AudioOwner::Published::VoipHolders() const {
  std::vector<std::string> out;
  for (const ClaimRecord& claim : claims) {
    if (HoldsLiveSession(claim.kind)) {
      out.push_back(claim.holder);
    }
  }
  return out;
}

std::vector<std::string> AudioOwner::VoipHolders() const {
  return Read()->VoipHolders();
}

void AudioOwner::NoteChanged() {
  if (publish_queued_.exchange(true)) {
    return; // a publish is queued: it reads what changed
  }
  Enqueue([this] { Publish(); });
}

void AudioOwner::NoteSpeakerChoice() {
  std::lock_guard lock(snapshot_mu_);
  auto next = std::make_shared<Published>(*snapshot_);
  next->version = snapshot_->version + 1;
  next->speaker_on = output_choice_.load() == 2;
  snapshot_ = std::move(next);
}

void AudioOwner::Publish() {
  publish_queued_.store(false);
  Published next;
  {
    std::lock_guard lock(snapshot_mu_);
    if (snapshot_) {
      next = *snapshot_;
    }
  }
  // The claims first, with no OS read: whoever waits for a claim (VoipHolders) sees it as soon as it is served.
  next.claims = claims_;
  next.system_call = told_;
  next.session_taken_since_ms = call_devices_.stopped_since_ms;
  StorePublished(next);
  // Then what the OS has, read here, on the owner's thread: the screen never reads the OS itself.
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  next.output = platform.CurrentOutput();
  next.route_for_log = platform.RouteStateForLog();
  next.supports_speaker_toggle = platform.SupportsSpeakerToggle();
  next.outputs = platform.Outputs();
  if (!claims_.empty()) {
    next.wait = DecideAudioTarget(ClaimsNow(), ReadFacts(Clock::now())).wait;
  } else {
    next.wait = WaitReason::None;
  }
  StorePublished(std::move(next));
}

void AudioOwner::StorePublished(Published next) {
  std::lock_guard lock(snapshot_mu_);
  next.version = snapshot_ ? snapshot_->version + 1 : 1;
  // Read now (no OS: the owner's or the platform's own state), so a choice noted meanwhile is not undone.
  next.speaker_on = output_choice_.load() == 2;
  next.interrupted = AudioSession::IsInterrupted();
  next.mic_silent_ms = mic_silent_ms_.load();
  snapshot_ = std::make_shared<const Published>(std::move(next));
}

void AudioOwner::PlatformChanged() {
  RunAndWait([this] {
    // A new platform (tests): nothing the owner applied holds there.
    applied_.reset();
    applied_output_ = Output::Unknown;
    streams_open_.clear();
    served_.reset();
    told_.reset();
    priority_since_.reset();
    owner_hold_ = false;
    call_devices_ = CallDevices{};
    next_taken_repair_ = Clock::time_point{};
    output_choice_.store(0);
    mic_silent_ms_.store(0);
    Publish();
  });
}

// The handle.

AudioOwner::Claim::Claim(Claim&& other) noexcept
    : id_(std::exchange(other.id_, 0)), posted_(std::exchange(other.posted_, 0)) {}

AudioOwner::Claim& AudioOwner::Claim::operator=(Claim&& other) noexcept {
  if (this != &other) {
    Release();
    id_ = std::exchange(other.id_, 0);
    posted_ = std::max(posted_, std::exchange(other.posted_, 0));
  }
  return *this;
}

AudioOwner::Claim::~Claim() {
  Release();
}

void AudioOwner::Claim::Release() {
  const uint64_t id = std::exchange(id_, 0);
  if (id == 0) {
    return;
  }
  AudioOwner& owner = Instance();
  posted_ = owner.Enqueue([&owner, id] {
    owner.ReleaseLocked(id);
    owner.Publish();
  });
}

void AudioOwner::Claim::WaitApplied() const {
  if (posted_ != 0) {
    Instance().WaitFor(posted_);
  }
}

} // namespace pp::media
