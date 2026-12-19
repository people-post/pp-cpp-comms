#include "media/AudioOwner.h"

#include "common/Logger.h"
#include "common/Utilities.h"
#include "media/AudioSessionPlatform.h"
#include "media/AutoreleasePool.h"
#include "media/MediaThreadName.h"

#include <algorithm>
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
      if (CurrentAudioSessionPlatform().TakesSteps()) {
        Walk();
      }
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

namespace {

bool HoldsLiveSession(const AudioOwner::ClaimKind kind) {
  return kind == AudioOwner::ClaimKind::Call || kind == AudioOwner::ClaimKind::Ringback;
}

bool TakesSteps() {
  return CurrentAudioSessionPlatform().TakesSteps();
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

// The claims. On a platform that takes steps each claim change walks the target (Walk); elsewhere each is served
// through the session's paths of before, as the AudioSession functions called them: the live session (Call, Ringback)
// by ActivateForVoip at each claim and each reapply, and by Deactivate once the last is taken back; the ring by
// ActivateForRing / ReleaseRing; a clip (and the end tone, a clip played) by the voice clips' activations / ReleaseVoice.

void AudioOwner::ServeLocked(const ClaimRecord& claim) {
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  if (platform.TakesSteps()) {
    if (HoldsLiveSession(claim.kind)) {
      // A new live claim applies the session again, as each did before (an SDL device may have rewritten it).
      applied_.reset();
    }
    Walk();
    return;
  }
  switch (claim.kind) {
    case ClaimKind::Call:
    case ClaimKind::Ringback:
      // Every claim applies the session again: the first activates it; a later one finds it rewritten maybe (an SDL
      // device opened meanwhile).
      platform.ActivateForVoip();
      break;
    case ClaimKind::Ring:
      platform.ActivateForRing();
      break;
    case ClaimKind::EndTone:
    case ClaimKind::Clip:
      if (claim.clip == ClipUse::Record) {
        platform.ActivateForVoiceRecording();
      } else {
        platform.ActivateForVoicePlayback();
      }
      break;
  }
}

void AudioOwner::AddLocked(ClaimRecord record) {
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
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  const bool live_left =
      std::any_of(claims_.begin(), claims_.end(), [](const ClaimRecord& c) { return HoldsLiveSession(c.kind); });
  if (platform.TakesSteps()) {
    if (owner_hold_ &&
        !std::any_of(claims_.begin(), claims_.end(), [](const ClaimRecord& c) { return c.kind == ClaimKind::Call; })) {
      EndOwnerHold(/*cleared=*/true); // nobody is on hold any more
    }
    Walk();
    if (HoldsLiveSession(kind) && !live_left) {
      platform.ClearCaptureAudioHints(); // a call's capture set them (AudioIo); the next one sets them again
    }
    return;
  }
  switch (kind) {
    case ClaimKind::Call:
    case ClaimKind::Ringback:
      if (!live_left) {
        platform.Deactivate();
        platform.ClearCaptureAudioHints(); // a call's capture set them (AudioIo); the next one sets them again
      }
      break;
    case ClaimKind::Ring:
      platform.ReleaseRing();
      break;
    case ClaimKind::EndTone:
    case ClaimKind::Clip:
      platform.ReleaseVoice();
      break;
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
    if (TakesSteps()) {
      applied_.reset();
      Walk();
    } else {
      CurrentAudioSessionPlatform().ActivateForVoip();
    }
    Publish();
  });
}

// The ring's and the clips' AudioSession functions are not paired the way a handle is (a release with nothing taken, a
// second activation): the owner keeps one claim of each. Where the platform takes no steps each call reaches the
// session as it did.

void AudioOwner::RingAndWait(const bool on) {
  RunAndWait([this, on] {
    std::erase_if(claims_, [this](const ClaimRecord& c) { return c.id == ring_claim_; });
    ring_claim_ = 0;
    if (on) {
      ring_claim_ = ++next_claim_id_;
      claims_.push_back(ClaimRecord{.id = ring_claim_, .kind = ClaimKind::Ring, .holder = "ring", .clip = {}});
    }
    if (TakesSteps()) {
      Walk();
    } else if (on) {
      CurrentAudioSessionPlatform().ActivateForRing();
    } else {
      CurrentAudioSessionPlatform().ReleaseRing();
    }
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
    if (TakesSteps()) {
      Walk();
    } else if (!use) {
      CurrentAudioSessionPlatform().ReleaseVoice();
    } else if (*use == ClipUse::Record) {
      CurrentAudioSessionPlatform().ActivateForVoiceRecording();
    } else {
      CurrentAudioSessionPlatform().ActivateForVoicePlayback();
    }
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
  return observed;
}

void AudioOwner::Walk() {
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
      if (result.ok) {
        OnActivated();
      } else {
        // The platform's hold (a refusal starts the call held) replaces the owner's.
        EndOwnerHold(/*cleared=*/false);
        if (result.priority && IsLive(*target.session)) {
          OnPriorityRefused();
        }
      }
      return true;
    }
    case audio_owner::StepKind::OpenDevices:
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
      applied_ = audio_owner::SessionShape{};
      applied_output_ = Output::Unknown;
      served_.reset();
      streams_open_.clear();
      priority_since_.reset();
      ++priority_gen_;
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
  priority_since_.reset();
  ++priority_gen_;
  // Whatever blocked the voice pair (the refusal, the wait) is over: the fallback's mismatch is retried at once.
  next_pair_ask_ = Clock::time_point{};
  pair_backoff_ = kPairRetryFirst;
  if (owner_hold_) {
    owner_hold_ = false;
    AudioSession::NotifyInterruptionEnded(); // the call's devices reopen (its handlers)
  }
}

/**
 * The call's activation was refused for priority (R14). Our own ring's activation still standing is let go at once,
 * once no system call is known up (AR015's point 4 as amended, DESIGN § The system call): a mixable activation
 * of ours keeps the session from being made non-mixable. Then the activation is retried at short steps.
 */
void AudioOwner::OnPriorityRefused() {
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  const Clock::time_point now = Clock::now();
  if (!priority_since_) {
    priority_since_ = now;
    priority_step_ = kPriorityFirstRetry;
    OwnerLog().info << "call's activation refused for priority: retrying at short steps";
  }
  if (platform.OwnMixableActivationStands() && !SystemCallUp(now)) {
    (void)platform.LetGoOwnMixableActivation();
  }
  EnqueueAfter(priority_step_, [this, gen = priority_gen_] { PriorityRetry(gen); });
}

void AudioOwner::PriorityRetry(const uint64_t gen) {
  if (gen != priority_gen_ || !priority_since_) {
    return; // taken, or the call ended
  }
  const Clock::time_point now = Clock::now();
  if (!HasLiveClaim() || !AudioSession::IsInterrupted()) {
    priority_since_.reset(); // resumed (the platform's own resume), or nobody wants it
    return;
  }
  if (now - *priority_since_ >= kPriorityRetryFor) {
    OwnerLog().info << "refusal for priority lasted " << kPriorityRetryFor.count() << " ms: the normal backoff goes on";
    priority_since_.reset();
    return;
  }
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  if (platform.OwnMixableActivationStands() && !SystemCallUp(now)) {
    (void)platform.LetGoOwnMixableActivation(); // the system call ended since the refusal
  }
  platform.ResumeForPriority();
  priority_step_ = std::min(priority_step_ * 2, kPriorityMaxStep);
  EnqueueAfter(priority_step_, [this, gen] { PriorityRetry(gen); });
}

/** The fallback's mismatch: the voice pair is asked for again, at once after what blocked it ended, then with backoff. */
void AudioOwner::AskForVoicePair() {
  const Clock::time_point now = Clock::now();
  if (now < next_pair_ask_ || !call_devices_.retry_pair) {
    return;
  }
  OwnerLog().info << "separate devices where the voice pair is the target: asking for the pair again (backoff "
                  << pair_backoff_.count() << " ms)";
  call_devices_.asked = true;
  next_pair_ask_ = now + pair_backoff_;
  const std::chrono::milliseconds wait = pair_backoff_;
  pair_backoff_ = std::min(pair_backoff_ * 2, kPairRetryCap);
  worker_->Post([retry = call_devices_.retry_pair] { retry(); });
  // Asked once per backoff step: past it, a report still separate is a mismatch again.
  EnqueueAfter(wait, [this, claim = call_devices_.claim] {
    if (call_devices_.claim == claim && call_devices_.asked) {
      call_devices_.asked = false;
      Walk();
    }
  });
}

void AudioOwner::ReportDevices(const Claim& claim, const DeviceSet devices, const bool has_voice_unit,
                               const bool voice_disabled, std::function<void()> retry_pair) {
  if (!claim) {
    return;
  }
  Enqueue([this, id = claim.Id(), devices, has_voice_unit, voice_disabled, retry = std::move(retry_pair)]() mutable {
    if (std::none_of(claims_.begin(), claims_.end(), [id](const ClaimRecord& c) { return c.id == id; })) {
      return; // taken back meanwhile
    }
    call_devices_.claim = id;
    call_devices_.devices = devices;
    call_devices_.has_voice_unit = has_voice_unit;
    call_devices_.voice_disabled = voice_disabled;
    call_devices_.retry_pair = std::move(retry);
    call_devices_.asked = false;
    if (TakesSteps()) {
      Walk();
    }
  });
}

void AudioOwner::NoteSystemCall(const SystemCallKind kind) {
  Enqueue([this, kind] {
    told_ = kind;
    told_at_ = Clock::now();
    OwnerLog().info << "system call up (told): "
                    << (kind == SystemCallKind::EndsAtOnce     ? "ends_at_once"
                        : kind == SystemCallKind::ShownPending ? "shown_pending"
                                                               : "calls_own");
    if (TakesSteps()) {
      Walk();
    }
    Publish();
  });
}

void AudioOwner::NoteSystemCallEnded() {
  Enqueue([this] {
    if (told_) {
      OwnerLog().info << "system call ended (told)";
    }
    told_.reset();
    if (TakesSteps()) {
      Walk();
    }
    Publish();
  });
}

void AudioOwner::SetOutputChoice(const std::optional<Output> choice) {
  output_choice_.store(!choice ? 0 : (*choice == Output::Speaker ? 2 : 1));
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  if (!platform.TakesSteps()) {
    // Where the owner takes no steps the choice reaches the session at once, as before (ao5 moves it).
    if (choice) {
      platform.SetSpeakerphoneOn(*choice == Output::Speaker);
    } else {
      platform.ForgetSpeakerChoice();
    }
    NoteSpeakerChoice();
    NoteChanged();
    return;
  }
  NoteSpeakerChoice();
  Enqueue([this, choice] {
    AudioSessionPlatform& session = CurrentAudioSessionPlatform();
    if (choice) {
      session.SetSpeakerphoneOn(*choice == Output::Speaker);
      OwnerLog().info << "output choice " << OutputWord(*choice);
    } else {
      session.ForgetSpeakerChoice();
    }
    // The platform applied it to an active session (its category, mode and route): observed as applied.
    if (applied_ && applied_->active && IsLive(*applied_)) {
      applied_output_ = choice.value_or(Output::Earpiece);
    }
    NoteDisturbance();
    Publish();
  });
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
  next->speaker_on = TakesSteps() ? output_choice_.load() == 2 : CurrentAudioSessionPlatform().IsSpeakerphoneOn();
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
  StorePublished(next);
  // Then what the OS has, read here, on the owner's thread: the screen never reads the OS itself.
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  next.output = platform.CurrentOutput();
  next.route_for_log = platform.RouteStateForLog();
  next.supports_speaker_toggle = platform.SupportsSpeakerToggle();
  next.outputs = platform.Outputs();
  if (platform.TakesSteps() && !claims_.empty()) {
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
  next.speaker_on = TakesSteps() ? output_choice_.load() == 2 : CurrentAudioSessionPlatform().IsSpeakerphoneOn();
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
    ++priority_gen_;
    owner_hold_ = false;
    call_devices_ = CallDevices{};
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
