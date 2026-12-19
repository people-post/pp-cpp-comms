#include "media/AudioOwner.h"

#include "media/AudioSessionPlatform.h"
#include "media/AutoreleasePool.h"
#include "media/MediaThreadName.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <thread>
#include <utility>
#include "media/types/Names.h"

namespace pp::media {

/**
 * The owner's serial thread: steps run one at a time, in the order posted. Each step has a sequence number; a waiter
 * waits for its step's number to be done (the steps finish in order, so "done" is one counter).
 */
struct AudioOwner::Queue {
  mutable std::mutex mu;
  mutable std::condition_variable work_cv;
  mutable std::condition_variable done_cv;
  std::deque<std::pair<uint64_t, std::function<void()>>> steps;
  uint64_t posted = 0;
  uint64_t done = 0;
  bool running = false;
  std::thread::id owner_thread;
  std::thread thread;

  void Run() {
    SetMediaThreadName("pp-audio-owner");
    std::unique_lock lock(mu);
    for (;;) {
      work_cv.wait(lock, [this] { return !steps.empty(); });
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
};

AudioOwner& AudioOwner::Instance() {
  // Never destroyed: its thread serves the session for the process's life, and a claim dropped at exit still reaches it.
  static AudioOwner* const owner = new AudioOwner();
  return *owner;
}

AudioOwner::AudioOwner() : queue_(std::make_unique<Queue>()) {
  Publish(); // the first read finds the platform's state; the thread is not running yet
  queue_->thread = std::thread([queue = queue_.get()] { queue->Run(); });
  {
    std::lock_guard lock(queue_->mu);
    queue_->owner_thread = queue_->thread.get_id();
  }
  queue_->thread.detach();
}

uint64_t AudioOwner::Enqueue(std::function<void()> fn) {
  std::lock_guard lock(queue_->mu);
  const uint64_t seq = ++queue_->posted;
  queue_->steps.emplace_back(seq, std::move(fn));
  queue_->work_cv.notify_one();
  return seq;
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
  return std::this_thread::get_id() == queue_->owner_thread;
}

bool AudioOwner::Idle() const {
  std::lock_guard lock(queue_->mu);
  return queue_->steps.empty() && !queue_->running;
}

// The claims. In ao3 each is served through the session's paths of today (AudioSessionPlatform), as the AudioSession
// functions called them: the live session (Call, Ringback) by ActivateForVoip at each claim and each reapply, and by
// Deactivate once the last is taken back; the ring by ActivateForRing / ReleaseRing; a clip (and the end tone, a clip
// played) by the voice clips' activations / ReleaseVoice.

namespace {

bool HoldsLiveSession(const AudioOwner::ClaimKind kind) {
  return kind == AudioOwner::ClaimKind::Call || kind == AudioOwner::ClaimKind::Ringback;
}

} // namespace

void AudioOwner::ServeLocked(const ClaimRecord& claim) {
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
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

void AudioOwner::ReleaseLocked(const uint64_t id) {
  const auto it = std::find_if(claims_.begin(), claims_.end(), [id](const ClaimRecord& c) { return c.id == id; });
  if (it == claims_.end()) {
    return;
  }
  const ClaimKind kind = it->kind;
  claims_.erase(it);
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  switch (kind) {
    case ClaimKind::Call:
    case ClaimKind::Ringback:
      if (std::none_of(claims_.begin(), claims_.end(), [](const ClaimRecord& c) { return HoldsLiveSession(c.kind); })) {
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
    claims_.push_back(record);
    ServeLocked(record);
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
    claims_.push_back(record);
    ServeLocked(record);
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
    if (std::any_of(claims_.begin(), claims_.end(), [](const ClaimRecord& c) { return HoldsLiveSession(c.kind); })) {
      CurrentAudioSessionPlatform().ActivateForVoip();
      Publish();
    }
  });
}

// The ring's and the clips' AudioSession functions are not paired the way a handle is (a release with nothing taken, a
// second activation): each call reaches the session as it did, and the owner keeps one claim of each for what it
// publishes.

void AudioOwner::RingAndWait(const bool on) {
  RunAndWait([this, on] {
    std::erase_if(claims_, [this](const ClaimRecord& c) { return c.id == ring_claim_; });
    ring_claim_ = 0;
    if (on) {
      ring_claim_ = ++next_claim_id_;
      claims_.push_back(ClaimRecord{.id = ring_claim_, .kind = ClaimKind::Ring, .holder = "ring", .clip = {}});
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
      if (*use == ClipUse::Record) {
        CurrentAudioSessionPlatform().ActivateForVoiceRecording();
      } else {
        CurrentAudioSessionPlatform().ActivateForVoicePlayback();
      }
    } else {
      CurrentAudioSessionPlatform().ReleaseVoice();
    }
    Publish();
  });
}

// What is published. Read on any thread under a lock held only to copy the pointer; written on the owner's thread
// (and once by the constructor, and by NoteSpeakerChoice, which reads no OS).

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
  next->speaker_on = CurrentAudioSessionPlatform().IsSpeakerphoneOn();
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
  StorePublished(next);
  // Then what the OS has, read here, on the owner's thread: the screen never reads the OS itself.
  AudioSessionPlatform& platform = CurrentAudioSessionPlatform();
  next.output = platform.CurrentOutput();
  next.route_for_log = platform.RouteStateForLog();
  next.supports_speaker_toggle = platform.SupportsSpeakerToggle();
  StorePublished(std::move(next));
}

void AudioOwner::StorePublished(Published next) {
  std::lock_guard lock(snapshot_mu_);
  next.version = snapshot_ ? snapshot_->version + 1 : 1;
  // Read now (no OS: the platform's own state), so a choice noted meanwhile (NoteSpeakerChoice) is not undone.
  next.speaker_on = CurrentAudioSessionPlatform().IsSpeakerphoneOn();
  next.interrupted = AudioSession::IsInterrupted();
  snapshot_ = std::make_shared<const Published>(std::move(next));
}

void AudioOwner::PlatformChanged() {
  RunAndWait([this] { Publish(); });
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
