#include "media/AudioOwner.h"
#include "media/AudioSession.h"
#include "media/AudioSessionPlatform.h"
#include "media/SdlSessionHint.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "media/types/Names.h"

namespace pp::media {
namespace {

// audio-resilience ao3: the audio owner in front of the session (AR015). Claims are posted and return a handle at
// once; the owner serves them in order on its one thread, with its steps (since ao5 on every platform); what it
// publishes is read without waiting on the OS.

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using ClaimKind = AudioOwner::ClaimKind;

int64_t MsSince(const Clock::time_point from) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - from).count();
}

bool WaitUntil(const std::function<bool()>& done, const std::chrono::milliseconds budget = 3s) {
  const auto deadline = Clock::now() + budget;
  while (!done() && Clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  return done();
}

/** A gate a platform call waits at until the test opens it. */
class Gate {
public:
  void Open() {
    std::lock_guard lock(mu_);
    open_ = true;
    cv_.notify_all();
  }
  void Pass() {
    std::unique_lock lock(mu_);
    cv_.wait_for(lock, 5s, [this] { return open_; });
  }

private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool open_ = false;
};

/** The step names a platform records: the live session, the ring, a clip played or recorded. */
const char* ShapeWord(const audio_owner::SessionShape& shape) {
  if (shape.category == audio_owner::SessionCategory::PlayAndRecord &&
      shape.mode == audio_owner::SessionMode::VoiceChat) {
    return "live";
  }
  if (shape.mixes_with_others) {
    return "ring";
  }
  return shape.category == audio_owner::SessionCategory::Playback ? "play" : "record";
}

/** The session's steps as the owner takes them (a desktop's: no outputs): in order, with the thread each ran on. */
class RecordingPlatform final : public AudioSessionPlatform {
public:
  SessionStepResult SetSessionCategory(const audio_owner::SessionShape& shape) override {
    Add(std::string("category:") + ShapeWord(shape));
    return {};
  }
  SessionStepResult ActivateSession(const audio_owner::SessionShape& shape) override {
    Add(std::string("activate:") + ShapeWord(shape));
    if (std::string(ShapeWord(shape)) == "live" && voip_gate) {
      voip_gate->Pass();
    }
    if (std::string(ShapeWord(shape)) == "ring") {
      if (const std::function<void()> hook = std::exchange(in_ring, nullptr)) {
        hook();
      }
    }
    return {};
  }
  void DeactivateSession() override { Add("deactivate"); }
  void ClearCaptureAudioHints() override { Add("clear_hints"); }
  bool SupportsSpeakerToggle() override { return true; }
  AudioSession::AudioOutput CurrentOutput() override {
    if (output_gate) {
      output_gate->Pass(); // a read of the OS that takes long
    }
    return output.load();
  }
  std::string RouteStateForLog() override { return "recording"; }

  std::vector<std::string> Calls() const {
    std::lock_guard lock(mu_);
    return calls_;
  }
  std::vector<std::thread::id> Threads() const {
    std::lock_guard lock(mu_);
    return threads_;
  }

  Gate* voip_gate = nullptr;
  Gate* output_gate = nullptr;
  std::function<void()> in_ring;
  std::atomic<AudioSession::AudioOutput> output{AudioSession::AudioOutput::Earpiece};

private:
  void Add(const std::string& what) {
    std::lock_guard lock(mu_);
    calls_.emplace_back(what);
    threads_.push_back(std::this_thread::get_id());
  }

  mutable std::mutex mu_;
  std::vector<std::string> calls_;
  std::vector<std::thread::id> threads_;
};

class AudioOwnerTest : public ::testing::Test {
protected:
  void SetUp() override { SetAudioSessionPlatformForTest(&platform_); }
  void TearDown() override {
    platform_.voip_gate = nullptr;
    platform_.output_gate = nullptr;
    SetAudioSessionPlatformForTest(nullptr);
  }

  static AudioOwner& Owner() { return AudioOwner::Instance(); }

  RecordingPlatform platform_;
};

// A claim is posted and its handle returned at once, while the owner is still in the OS's activation; the owner serves
// it on its own thread, and publishes it once served.
TEST_F(AudioOwnerTest, AClaimReturnsAtOnceAndTheOwnerServesIt) {
  Gate activation;
  platform_.voip_gate = &activation;
  const auto from = Clock::now();
  AudioOwner::Claim claim = Owner().Post(ClaimKind::Call, "call:a");
  EXPECT_LT(MsSince(from), 4000) << "the post waited for the OS"; // the gate holds for 5 s
  ASSERT_TRUE(claim);
  ASSERT_TRUE(WaitUntil([this] { return platform_.Calls().size() == 2; })); // the category, then the activation
  EXPECT_TRUE(Owner().VoipHolders().empty()) << "published before it was served";
  activation.Open();
  claim.WaitApplied();
  EXPECT_EQ(Owner().VoipHolders(), std::vector<std::string>{"call:a"});
  EXPECT_NE(platform_.Threads().front(), std::this_thread::get_id()) << "served on the caller's thread";
  claim.Release();
  claim.WaitApplied();
}

// Dropping the handle takes the claim back: the last live-session claim gone, the session is released.
TEST_F(AudioOwnerTest, DroppingTheHandleTakesTheClaimBack) {
  {
    AudioOwner::Claim claim = Owner().Post(ClaimKind::Call, "call:a");
    claim.WaitApplied();
  }
  ASSERT_TRUE(WaitUntil([] { return AudioOwner::Instance().Idle(); }));
  EXPECT_EQ(platform_.Calls(),
            (std::vector<std::string>{"category:live", "activate:live", "deactivate", "clear_hints"}));
  EXPECT_TRUE(Owner().VoipHolders().empty());
}

// The call and the ringback are each their own claim: one taken back never ends the other's session. Each live claim
// applies the session again (a library may have rewritten it).
TEST_F(AudioOwnerTest, OnlyTheLastLiveSessionClaimReleasesTheSession) {
  AudioOwner::Claim ringback = Owner().Post(ClaimKind::Ringback, "ringback");
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  EXPECT_EQ(Owner().VoipHolders(), (std::vector<std::string>{"ringback", "call:a"}));
  call.Release();
  call.WaitApplied();
  const std::vector<std::string> applied{"category:live", "activate:live", "category:live", "activate:live"};
  EXPECT_EQ(platform_.Calls(), applied);
  EXPECT_EQ(Owner().VoipHolders(), std::vector<std::string>{"ringback"});
  ringback.Release();
  ringback.WaitApplied();
  std::vector<std::string> released = applied;
  released.insert(released.end(), {"deactivate", "clear_hints"});
  EXPECT_EQ(platform_.Calls(), released);
}

// The steps run one at a time, in the order posted, all on the owner's one thread, whichever thread posted them: the
// ring, a clip it outranks, the call that outranks both (each live claim applies the session anew), the call applied
// again, and the releases (the last one deactivates).
TEST_F(AudioOwnerTest, StepsRunInTheOrderPostedOnOneThread) {
  AudioOwner::Claim ring = Owner().Post(ClaimKind::Ring, "ring");
  AudioOwner::Claim clip = Owner().Post(ClaimKind::Clip, "clip", AudioOwner::ClipUse::Record);
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  Owner().Reapply(call);
  ring.Release();
  clip.Release();
  call.Release();
  call.WaitApplied();
  EXPECT_EQ(platform_.Calls(),
            (std::vector<std::string>{"category:ring", "activate:ring", "category:live", "activate:live",
                                      "category:live", "activate:live", "deactivate", "clear_hints"}));
  const std::vector<std::thread::id> threads = platform_.Threads();
  for (const std::thread::id id : threads) {
    EXPECT_EQ(id, threads.front());
  }

  std::vector<std::thread> posters;
  for (int i = 0; i < 4; ++i) {
    posters.emplace_back([] {
      for (int j = 0; j < 10; ++j) {
        AudioOwner::Claim claim = AudioOwner::Instance().Post(ClaimKind::Ringback, "ringback");
        claim.Release();
        claim.WaitApplied();
      }
    });
  }
  for (std::thread& poster : posters) {
    poster.join();
  }
  for (const std::thread::id id : platform_.Threads()) {
    EXPECT_EQ(id, threads.front());
  }
  EXPECT_TRUE(Owner().VoipHolders().empty());
}

// The screen's reads take what the owner published: they return at once while the owner is in a slow read of the OS
// (G18, I5), with what it last published.
TEST_F(AudioOwnerTest, TheScreensReadsNeverWaitOnASlowOsCall) {
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  ASSERT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Earpiece);

  Gate slow_read;
  platform_.output_gate = &slow_read;
  platform_.output.store(AudioSession::AudioOutput::Speaker);
  Owner().NoteChanged(); // the owner publishes again: its read of the output hangs at the gate
  ASSERT_TRUE(WaitUntil([] { return !AudioOwner::Instance().Idle(); }));
  // The gate holds for 5 s. The quickest read says what a read costs: a busy machine slows some of them, a wait all.
  int64_t quickest = std::numeric_limits<int64_t>::max();
  int64_t slowest = 0;
  for (int i = 0; i < 20; ++i) {
    const auto from = Clock::now();
    EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Earpiece) << "the last published";
    (void)AudioSession::RouteStateForLog();
    (void)AudioSession::SupportsSpeakerToggle();
    (void)AudioSession::IsSpeakerphoneOn();
    (void)AudioSession::VoipHolders();
    const int64_t took = MsSince(from);
    quickest = std::min(quickest, took);
    slowest = std::max(slowest, took);
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_LT(quickest, 20) << "the screen's reads waited on the owner's read of the OS";
  EXPECT_LT(slowest, 4000) << "a screen read waited on the owner's read of the OS";
  slow_read.Open();
  ASSERT_TRUE(WaitUntil([] { return AudioSession::CurrentOutput() == AudioSession::AudioOutput::Speaker; }));
  platform_.output_gate = nullptr;
  call.Release();
  call.WaitApplied();
}

// The speaker choice is published at once (it is the platform's own state, not the OS's).
TEST_F(AudioOwnerTest, TheSpeakerChoiceIsPublishedAtOnce) {
  AudioSession::SetSpeakerphoneOn(true);
  EXPECT_TRUE(AudioSession::IsSpeakerphoneOn());
  AudioSession::SetSpeakerphoneOn(false);
  EXPECT_FALSE(AudioSession::IsSpeakerphoneOn());
}

// The AudioSession functions of today are the owner's claims: each reaches the session through the owner's steps, in
// the order called, and returns once it has (the ring's and the clips' as the VoipHold's).
TEST_F(AudioOwnerTest, TheAudioSessionFunctionsAreClaims) {
  AudioSession::ActivateForRing();
  AudioSession::ReleaseRing();
  AudioSession::ActivateForVoicePlayback();
  AudioSession::ReleaseVoice();
  AudioSession::ActivateForVoiceRecording();
  AudioSession::ReleaseVoice();
  AudioSession::VoipHold hold = AudioSession::VoipHold::Take("ringback");
  EXPECT_EQ(AudioSession::VoipHolders(), std::vector<std::string>{"ringback"});
  AudioSession::ReapplyVoip();
  AudioSession::ActivateForRing(); // under the ringback: a claim, not served
  EXPECT_EQ(Owner().Read()->claims.size(), 2U);
  AudioSession::ReleaseRing();
  hold.Release();
  EXPECT_EQ(platform_.Calls(),
            (std::vector<std::string>{"category:ring", "activate:ring", "deactivate", "category:play", "activate:play",
                                      "deactivate", "category:record", "activate:record", "deactivate", "category:live",
                                      "activate:live", "category:live", "activate:live", "deactivate", "clear_hints"}));
  EXPECT_TRUE(Owner().Read()->claims.empty());
  AudioSession::ReapplyVoip(); // nobody holds the live session: nothing
  EXPECT_EQ(platform_.Calls().size(), 15U);
}

// A session function called from inside the owner's step (a platform path that calls back) runs there at once: it
// never waits for the owner, which is itself.
TEST_F(AudioOwnerTest, ACallFromTheOwnersStepRunsAtOnce) {
  std::atomic<bool> on_owner{false};
  platform_.in_ring = [&on_owner] {
    on_owner.store(AudioOwner::Instance().OnOwnerThread());
    AudioSession::ReapplyVoip(); // a waiting function: nobody holds the live session, so it only runs
  };
  AudioSession::ActivateForRing();
  AudioSession::ReleaseRing();
  EXPECT_TRUE(on_owner.load());
  EXPECT_EQ(platform_.Calls(), (std::vector<std::string>{"category:ring", "activate:ring", "deactivate"}));
}

// A test's platform set in place: everything queued for the one before has run, and its state is published at once.
TEST_F(AudioOwnerTest, APlatformSetInPlaceIsPublishedAtOnce) {
  RecordingPlatform other;
  other.output.store(AudioSession::AudioOutput::Bluetooth);
  AudioSession::SetSpeakerphoneOn(true);
  SetAudioSessionPlatformForTest(&other);
  EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Bluetooth);
  EXPECT_FALSE(AudioSession::IsSpeakerphoneOn()) << "the choice was the platform before's";
  SetAudioSessionPlatformForTest(&platform_);
  EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Earpiece);
}

// ao4: the owner walks its target on a platform that takes its steps (DESIGN § Reconciliation: ordered steps toward the
// target). The steps as the owner takes them, in order, with what each did.

/**
 * A phone's platform for the owner's steps; a refusal for priority holds the call as the iOS session does, and its
 * resume tries again every 100 ms (refused while `refusals` lasts).
 */
class SteppingPlatform final : public AudioSessionPlatform {
public:
  ~SteppingPlatform() override { StopResume(); }
  SessionStepResult SetSessionCategory(const audio_owner::SessionShape& shape) override {
    Add(Live(shape) ? "category:live" : (shape.mixes_with_others ? "category:ring" : "category:clip"));
    SessionStepResult out;
    out.renew_activation = true;
    return out;
  }
  SessionStepResult ActivateSession(const audio_owner::SessionShape& shape) override {
    Add(Live(shape) ? "activate:live" : "activate:short");
    if (Live(shape) && refusals.load() > 0) {
      --refusals;
      AudioSession::NotifyInterruptionBegan(); // the call starts held, as the session's retry chain holds it
      StartResume();
      SessionStepResult out;
      out.ok = false;
      out.priority = true;
      out.code = 561017449;
      return out;
    }
    mixable.store(shape.mixes_with_others);
    return {};
  }
  void ApplySessionOutput(const AudioSession::AudioOutput output) override {
    Add(output == AudioSession::AudioOutput::Speaker ? "output:speaker" : "output:earpiece");
  }
  void DeactivateSession() override {
    Add("deactivate");
    mixable.store(false);
  }
  void ClearCaptureAudioHints() override { Add("clear_hints"); }
  std::vector<AudioSession::AudioOutput> Outputs() override { return outputs; }
  bool SupportsSpeakerToggle() override { return true; }
  bool OwnMixableActivationStands() override { return mixable.load(); }
  bool LetGoOwnMixableActivation() override {
    Add("let_go");
    mixable.store(false);
    return true;
  }
  /** The platform's own resume (iOS: the retry chain), off the owner's thread. */
  void StartResume() {
    StopResume();
    resume_stop_.store(false);
    resume_ = std::thread([this] {
      while (!resume_stop_.load()) {
        std::this_thread::sleep_for(100ms);
        if (resume_stop_.load() || !AudioSession::IsInterrupted()) {
          return;
        }
        Add("resume");
        if (refusals.load() > 0) {
          --refusals;
          continue;
        }
        AudioSession::NotifyInterruptionEnded();
        return;
      }
    });
  }
  void StopResume() {
    resume_stop_.store(true);
    if (resume_.joinable() && resume_.get_id() != std::this_thread::get_id()) {
      resume_.join();
    }
  }

  std::vector<std::string> Calls() const {
    std::lock_guard lock(mu_);
    return calls_;
  }
  std::vector<int64_t> Times() const {
    std::lock_guard lock(mu_);
    return times_;
  }
  int Count(const std::string& what) const {
    const std::vector<std::string> calls = Calls();
    return static_cast<int>(std::count(calls.begin(), calls.end(), what));
  }
  void Clear() {
    std::lock_guard lock(mu_);
    calls_.clear();
    times_.clear();
  }

  std::atomic<int> refusals{0};
  std::atomic<bool> mixable{false};
  std::vector<AudioSession::AudioOutput> outputs{AudioSession::AudioOutput::Earpiece,
                                                 AudioSession::AudioOutput::Speaker};

private:
  static bool Live(const audio_owner::SessionShape& shape) {
    return shape.category == audio_owner::SessionCategory::PlayAndRecord &&
           shape.mode == audio_owner::SessionMode::VoiceChat;
  }
  void Add(const char* what) {
    std::lock_guard lock(mu_);
    calls_.emplace_back(what);
    times_.push_back(MsSince(start_));
  }

  const Clock::time_point start_ = Clock::now();
  mutable std::mutex mu_;
  std::vector<std::string> calls_;
  std::vector<int64_t> times_;
  std::thread resume_;
  std::atomic<bool> resume_stop_{false};
};

class AudioOwnerStepsTest : public ::testing::Test {
protected:
  void SetUp() override {
    AudioSession::ClearInterruption();
    SetAudioSessionPlatformForTest(&platform_);
  }
  void TearDown() override {
    platform_.StopResume();
    SetAudioSessionPlatformForTest(nullptr);
    AudioSession::ClearInterruption();
  }

  static AudioOwner& Owner() { return AudioOwner::Instance(); }
  /** Until the owner ran everything posted so far. */
  static void Applied() {
    ASSERT_TRUE(WaitUntil([] { return AudioOwner::Instance().Idle(); }));
  }
  static std::vector<std::string> Only(const std::vector<std::string>& calls, const std::vector<std::string>& kinds) {
    std::vector<std::string> out;
    for (const std::string& call : calls) {
      if (std::find(kinds.begin(), kinds.end(), call) != kinds.end()) {
        out.push_back(call);
      }
    }
    return out;
  }

  SteppingPlatform platform_;
};

// The ordered steps: the category, then the activation, then the output. Ring → call is one category change on the
// session, which stays active (no release between them); the empty target's last step is the deactivation.
TEST_F(AudioOwnerStepsTest, RingThenCallThenNothingInDesignsOrder) {
  AudioSession::ActivateForRing();
  EXPECT_EQ(platform_.Calls(), (std::vector<std::string>{"category:ring", "activate:short"}));
  platform_.Clear();
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  AudioSession::ReleaseRing();
  EXPECT_EQ(platform_.Calls(), (std::vector<std::string>{"category:live", "activate:live", "output:earpiece"}));
  platform_.Clear();
  call.Release();
  call.WaitApplied();
  EXPECT_EQ(platform_.Calls(), (std::vector<std::string>{"deactivate", "clear_hints"}));
}

// AR015's point 4 as amended (2026-12-18): a refusal for priority while our own ring's activation stands, and no system
// call is up, lets that activation go at once — not after the 5 s of retries — while the platform tries again.
TEST_F(AudioOwnerStepsTest, ARefusalWhileOurRingStandsLetsItGoAtOnceThenRetries) {
  AudioSession::ActivateForRing();
  platform_.refusals.store(2); // the activation and the first retry are refused
  platform_.Clear();
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  EXPECT_TRUE(AudioSession::IsInterrupted()) << "the call is held while refused";
  ASSERT_TRUE(WaitUntil([] { return !AudioSession::IsInterrupted(); }, 2s)) << "never taken";
  const std::vector<std::string> calls = platform_.Calls();
  const std::vector<int64_t> times = platform_.Times();
  EXPECT_EQ(Only(calls, {"activate:live", "let_go", "resume"}),
            (std::vector<std::string>{"activate:live", "let_go", "resume", "resume"}));
  const auto let_go = std::find(calls.begin(), calls.end(), "let_go") - calls.begin();
  const auto activate = std::find(calls.begin(), calls.end(), "activate:live") - calls.begin();
  EXPECT_LE(times[static_cast<size_t>(let_go)] - times[static_cast<size_t>(activate)], 50) << "let go at once";
  EXPECT_EQ(platform_.Count("let_go"), 1) << "let go once: the walks after it find nothing standing";
  AudioSession::ReleaseRing();
}

// While a system call is up that is not the call's own, nothing is let go and nothing is tried: the call waits on hold
// and says why (I2, the published wait); its end (the product's notice) activates, and a refusal then is repaired.
TEST_F(AudioOwnerStepsTest, WhileASystemCallIsUpNothingIsTriedOrLetGo) {
  AudioSession::ActivateForRing();
  Owner().NoteSystemCall(audio_owner::SystemCallKind::ShownPending);
  platform_.Clear();
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  AudioSession::ReleaseRing();
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(Only(platform_.Calls(), {"activate:live", "let_go", "deactivate", "resume"}), std::vector<std::string>{});
  EXPECT_TRUE(AudioSession::IsInterrupted()) << "the call is on hold";
  EXPECT_EQ(Owner().Read()->wait, AudioOwner::WaitReason::SystemCall);
  platform_.refusals.store(1);
  Owner().NoteSystemCallEnded();
  ASSERT_TRUE(WaitUntil([] { return !AudioSession::IsInterrupted(); }, 2s));
  EXPECT_EQ(Only(platform_.Calls(), {"activate:live", "let_go", "resume"}),
            (std::vector<std::string>{"activate:live", "let_go", "resume"}));
  // Published on the owner's thread after the hold is cleared: wait for it, not for a time.
  EXPECT_TRUE(WaitUntil([] { return AudioOwner::Instance().Read()->wait == AudioOwner::WaitReason::None; }, 1s));
}

// A system call reported to end at once that never ends holds the owner at most its bound (3 s from its report).
TEST_F(AudioOwnerStepsTest, ACallReportedToEndAtOnceHoldsAtMostItsBound) {
  Owner().NoteSystemCall(audio_owner::SystemCallKind::EndsAtOnce);
  const auto told = Clock::now();
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  EXPECT_EQ(platform_.Count("activate:live"), 0);
  ASSERT_TRUE(WaitUntil([this] { return platform_.Count("activate:live") == 1; }, 4s));
  const int64_t waited = MsSince(told);
  EXPECT_GE(waited, AudioOwner::kEndsAtOnceBound.count() - 50);
  EXPECT_LE(waited, AudioOwner::kEndsAtOnceBound.count() + 500);
  // The hold is cleared after the activation it waited for: wait for it, not for a time.
  EXPECT_TRUE(WaitUntil([] { return !AudioSession::IsInterrupted(); }, 1s)) << "off hold once activated";
}

// What is served is left alone by a system call: a second push during a live call puts nothing on hold.
TEST_F(AudioOwnerStepsTest, ALiveCallIsLeftAloneByASystemCall) {
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  platform_.Clear();
  Owner().NoteSystemCall(audio_owner::SystemCallKind::EndsAtOnce);
  Owner().Reapply(call); // a reopen during it: the session is the call's, applied again
  call.WaitApplied();
  EXPECT_FALSE(AudioSession::IsInterrupted());
  EXPECT_EQ(Owner().Read()->wait, AudioOwner::WaitReason::None);
  Owner().NoteSystemCallEnded();
  Applied();
}

// Separate devices on a device with a voice-processing unit are a mismatch: the device worker asks the claimant for the
// pair again (off the owner's thread), then not again before the backoff (2 s).
TEST_F(AudioOwnerStepsTest, TheFallbackToSeparateDevicesIsAMismatch) {
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  std::atomic<int> asked{0};
  std::atomic<bool> on_owner_thread{false};
  const auto ask = [&] {
    ++asked;
    on_owner_thread.store(AudioOwner::Instance().OnOwnerThread());
  };
  Owner().ReportDevices(call, AudioOwner::DeviceSet::Separate, /*has_voice_unit=*/true, /*voice_disabled=*/false, ask);
  ASSERT_TRUE(WaitUntil([&] { return asked.load() == 1; }, 1s));
  EXPECT_FALSE(on_owner_thread.load()) << "the device worker asks, not the owner's thread";
  Owner().ReportDevices(call, AudioOwner::DeviceSet::Separate, true, false, ask);
  std::this_thread::sleep_for(500ms);
  EXPECT_EQ(asked.load(), 1) << "not again before the backoff";
  // Without a unit, or with voice processing given up for the call (I3), separate devices are the target.
  Owner().ReportDevices(call, AudioOwner::DeviceSet::Separate, false, false, ask);
  Owner().ReportDevices(call, AudioOwner::DeviceSet::Separate, true, true, ask);
  std::this_thread::sleep_for(AudioOwner::kPairRetryFirst);
  EXPECT_EQ(asked.load(), 1);
  call.Release();
  call.WaitApplied();
}

// The session taken (G19): the served call's devices do not run with no word from the OS. It is published (I2) and
// repaired from the activation, without a category step; the devices reopen after it (asked off the owner's thread).
// Their running clears it; a "not running" told again after the repair repairs again, at most once a second.
TEST_F(AudioOwnerStepsTest, TheSessionTakenIsRepairedFromTheActivation) {
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  std::atomic<int> reopened{0};
  std::atomic<bool> on_owner_thread{false};
  Owner().ReportDevices(
      call, AudioOwner::DeviceSet::VoicePair, /*has_voice_unit=*/true, /*voice_disabled=*/false, [] {},
      [&] {
        on_owner_thread.store(AudioOwner::Instance().OnOwnerThread());
        ++reopened;
      });
  Applied();
  platform_.Clear();
  EXPECT_EQ(Owner().Read()->session_taken_since_ms, 0);
  Owner().NoteDevicesRunning(call, false);
  ASSERT_TRUE(WaitUntil([&] { return reopened.load() == 1; }, 1s));
  EXPECT_FALSE(on_owner_thread.load()) << "the device worker asks, not the owner's thread";
  EXPECT_EQ(Only(platform_.Calls(), {"category:live", "activate:live"}), (std::vector<std::string>{"activate:live"}));
  ASSERT_TRUE(WaitUntil([] { return AudioOwner::Instance().Read()->session_taken_since_ms > 0; }, 1s));
  Owner().NoteDevicesRunning(call, true);
  ASSERT_TRUE(WaitUntil([] { return AudioOwner::Instance().Read()->session_taken_since_ms == 0; }, 1s));
  const auto second = Clock::now();
  Owner().NoteDevicesRunning(call, false);
  ASSERT_TRUE(WaitUntil([&] { return reopened.load() == 2; }, 2s));
  EXPECT_GE(MsSince(second), AudioOwner::kTakenRepairGap.count() - 50) << "not at speed";
  const auto third = Clock::now();
  Owner().NoteDevicesRunning(call, false); // still not running after the repair's reopen: repaired again
  ASSERT_TRUE(WaitUntil([&] { return reopened.load() == 3; }, 2s));
  EXPECT_GE(MsSince(third), AudioOwner::kTakenRepairGap.count() - 50) << "not at speed";
  EXPECT_EQ(Only(platform_.Calls(), {"activate:live"}).size(), 3U);
  call.Release();
  call.WaitApplied();
  EXPECT_EQ(Owner().Read()->session_taken_since_ms, 0) << "gone with the claim";
}

// AR015's prevention (G19): SDL keeps off the session while the owner holds any claim (the ring and clips too, not
// only a call), and is let go when it holds none.
TEST_F(AudioOwnerStepsTest, SdlKeepsOffTheSessionWhileAnyClaimIsHeld) {
  Applied();
  EXPECT_FALSE(SdlSessionHintHeld());
  for (const ClaimKind kind :
       {ClaimKind::Ring, ClaimKind::Clip, ClaimKind::EndTone, ClaimKind::Ringback, ClaimKind::Call}) {
    AudioOwner::Claim claim = Owner().Post(kind, "held", AudioOwner::ClipUse::Play);
    claim.WaitApplied();
    EXPECT_TRUE(SdlSessionHintHeld()) << audio_owner::ClaimKindName(kind);
    claim.Release();
    claim.WaitApplied();
    EXPECT_FALSE(SdlSessionHintHeld()) << audio_owner::ClaimKindName(kind);
  }
  AudioOwner::Claim ring = Owner().Post(ClaimKind::Ring, "ring");
  AudioOwner::Claim clip = Owner().Post(ClaimKind::Clip, "clip", AudioOwner::ClipUse::Play);
  ring.Release();
  ring.WaitApplied();
  EXPECT_TRUE(SdlSessionHintHeld()) << "the clip still holds it";
  clip.Release();
  clip.WaitApplied();
  EXPECT_FALSE(SdlSessionHintHeld());
}

// The end tone posted at the hang-up keeps the session: the call's claim dropped releases nothing; the tone's does.
TEST_F(AudioOwnerStepsTest, TheEndToneKeepsTheSessionAfterTheCall) {
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  AudioOwner::Claim tone = Owner().Post(ClaimKind::EndTone, "end_tone", AudioOwner::ClipUse::Play);
  tone.WaitApplied();
  platform_.Clear();
  call.Release();
  call.WaitApplied();
  EXPECT_EQ(platform_.Count("deactivate"), 0);
  EXPECT_EQ(platform_.Count("category:clip"), 0) << "no category change for a second's tone";
  tone.Release();
  tone.WaitApplied();
  EXPECT_EQ(platform_.Count("deactivate"), 1);
}

// The output choice is the Call claim's, applied when the device has that output, with the call's settings (the speaker
// as its output, in a category step on the active session, no new activation); a device with one output plays there.
TEST_F(AudioOwnerStepsTest, TheOutputChoiceIsAppliedAmongTheOutputs) {
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  platform_.Clear();
  Owner().SetOutputChoiceAndWait(AudioSession::AudioOutput::Speaker);
  EXPECT_TRUE(AudioSession::IsSpeakerphoneOn());
  EXPECT_EQ(platform_.Calls(), (std::vector<std::string>{"category:live", "activate:live", "output:speaker"}));
  platform_.Clear();
  Owner().SetOutputChoiceAndWait(std::nullopt); // forgotten: the earpiece, the default
  EXPECT_FALSE(AudioSession::IsSpeakerphoneOn());
  EXPECT_EQ(platform_.Calls().back(), "output:earpiece");
  platform_.Clear();
  Owner().SetOutputChoice(AudioSession::AudioOutput::Speaker);
  EXPECT_TRUE(AudioSession::IsSpeakerphoneOn()) << "published at once";
  Applied();
  platform_.Clear();
  platform_.outputs = {AudioSession::AudioOutput::Speaker}; // a tablet: one output
  Owner().SetOutputChoice(AudioSession::AudioOutput::Earpiece);
  Owner().Reapply(call);
  call.WaitApplied();
  EXPECT_EQ(platform_.Calls().back(), "output:speaker") << "a tablet plays on its one output, chosen or not";
  Owner().SetOutputChoice(std::nullopt);
  call.Release();
  call.WaitApplied();
}

} // namespace
} // namespace pp::media
