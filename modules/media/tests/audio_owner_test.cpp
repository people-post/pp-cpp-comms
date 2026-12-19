#include "media/AudioOwner.h"
#include "media/AudioSession.h"
#include "media/AudioSessionPlatform.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "media/types/Names.h"

namespace pp::media {
namespace {

// audio-resilience ao3: the audio owner in front of the session (AR015). Claims are posted and return a handle at
// once; the owner serves them in order on its one thread, through the session's paths of today; what it publishes is
// read without waiting on the OS.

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

/** The session's entry points as the owner calls them: in order, with the thread each ran on. */
class RecordingPlatform final : public AudioSessionPlatform {
public:
  void ActivateForVoip() override {
    Add("voip");
    if (voip_gate) {
      voip_gate->Pass();
    }
  }
  void Deactivate() override { Add("deactivate"); }
  void ClearCaptureAudioHints() override { Add("clear_hints"); }
  void ActivateForRing() override {
    Add("ring");
    if (in_ring) {
      in_ring();
    }
  }
  void ReleaseRing() override { Add("release_ring"); }
  void ActivateForVoicePlayback() override { Add("play"); }
  void ActivateForVoiceRecording() override { Add("record"); }
  void ReleaseVoice() override { Add("release_voice"); }
  bool SupportsSpeakerToggle() override { return true; }
  bool IsSpeakerphoneOn() override { return speaker.load(); }
  void SetSpeakerphoneOn(const bool on) override { speaker.store(on); }
  AudioSession::AudioOutput CurrentOutput() override {
    if (output_gate) {
      output_gate->Pass(); // a read of the OS that takes long
    }
    return output.load();
  }
  std::string RouteStateForLog() override { return "speaker_wanted=" + std::string(speaker.load() ? "1" : "0"); }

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
  std::atomic<bool> speaker{false};
  std::atomic<AudioSession::AudioOutput> output{AudioSession::AudioOutput::Earpiece};

private:
  void Add(const char* what) {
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
  EXPECT_LT(MsSince(from), 100) << "the post waited for the OS";
  ASSERT_TRUE(claim);
  ASSERT_TRUE(WaitUntil([this] { return platform_.Calls().size() == 1; }));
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
  EXPECT_EQ(platform_.Calls(), (std::vector<std::string>{"voip", "deactivate", "clear_hints"}));
  EXPECT_TRUE(Owner().VoipHolders().empty());
}

// The call and the ringback are each their own claim: one taken back never ends the other's session.
TEST_F(AudioOwnerTest, OnlyTheLastLiveSessionClaimReleasesTheSession) {
  AudioOwner::Claim ringback = Owner().Post(ClaimKind::Ringback, "ringback");
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  call.WaitApplied();
  EXPECT_EQ(Owner().VoipHolders(), (std::vector<std::string>{"ringback", "call:a"}));
  call.Release();
  call.WaitApplied();
  EXPECT_EQ(platform_.Calls(), (std::vector<std::string>{"voip", "voip"}));
  EXPECT_EQ(Owner().VoipHolders(), std::vector<std::string>{"ringback"});
  ringback.Release();
  ringback.WaitApplied();
  EXPECT_EQ(platform_.Calls(), (std::vector<std::string>{"voip", "voip", "deactivate", "clear_hints"}));
}

// The steps run one at a time, in the order posted, all on the owner's one thread, whichever thread posted them.
TEST_F(AudioOwnerTest, StepsRunInTheOrderPostedOnOneThread) {
  AudioOwner::Claim call = Owner().Post(ClaimKind::Call, "call:a");
  AudioOwner::Claim ring = Owner().Post(ClaimKind::Ring, "ring");
  AudioOwner::Claim clip = Owner().Post(ClaimKind::Clip, "clip", AudioOwner::ClipUse::Record);
  Owner().Reapply(call);
  ring.Release();
  clip.Release();
  call.Release();
  call.WaitApplied();
  EXPECT_EQ(platform_.Calls(), (std::vector<std::string>{"voip", "ring", "record", "voip", "release_ring",
                                                         "release_voice", "deactivate", "clear_hints"}));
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
  int64_t slowest = 0;
  for (int i = 0; i < 20; ++i) {
    const auto from = Clock::now();
    EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Earpiece) << "the last published";
    (void)AudioSession::RouteStateForLog();
    (void)AudioSession::SupportsSpeakerToggle();
    (void)AudioSession::IsSpeakerphoneOn();
    (void)AudioSession::VoipHolders();
    slowest = std::max(slowest, MsSince(from));
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_LT(slowest, 20) << "a screen read waited on the owner's read of the OS";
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

// The AudioSession functions of today are the owner's claims: each still reaches the session, in the order called, and
// returns once it has (the ring's and the clips' as the VoipHold's).
TEST_F(AudioOwnerTest, TheAudioSessionFunctionsAreClaims) {
  AudioSession::VoipHold hold = AudioSession::VoipHold::Take("ringback");
  EXPECT_EQ(AudioSession::VoipHolders(), std::vector<std::string>{"ringback"});
  AudioSession::ReapplyVoip();
  AudioSession::ActivateForRing();
  EXPECT_EQ(Owner().Read()->claims.size(), 2U);
  AudioSession::ReleaseRing();
  AudioSession::ActivateForVoicePlayback();
  AudioSession::ReleaseVoice();
  AudioSession::ActivateForVoiceRecording();
  AudioSession::ReleaseVoice();
  hold.Release();
  EXPECT_EQ(platform_.Calls(),
            (std::vector<std::string>{"voip", "voip", "ring", "release_ring", "play", "release_voice", "record",
                                      "release_voice", "deactivate", "clear_hints"}));
  EXPECT_TRUE(Owner().Read()->claims.empty());
  AudioSession::ReapplyVoip(); // nobody holds the live session: nothing
  EXPECT_EQ(platform_.Calls().size(), 10U);
}

// A session function called from inside the owner's step (a platform path that calls back) runs there at once: it
// never waits for the owner, which is itself.
TEST_F(AudioOwnerTest, ACallFromTheOwnersStepRunsAtOnce) {
  std::atomic<bool> on_owner{false};
  platform_.in_ring = [&on_owner] {
    on_owner.store(AudioOwner::Instance().OnOwnerThread());
    AudioSession::ReleaseVoice();
  };
  AudioSession::ActivateForRing();
  platform_.in_ring = nullptr;
  AudioSession::ReleaseRing();
  EXPECT_TRUE(on_owner.load());
  EXPECT_EQ(platform_.Calls(), (std::vector<std::string>{"ring", "release_voice", "release_ring"}));
}

// A test's platform set in place: everything queued for the one before has run, and its state is published at once.
TEST_F(AudioOwnerTest, APlatformSetInPlaceIsPublishedAtOnce) {
  RecordingPlatform other;
  other.output.store(AudioSession::AudioOutput::Bluetooth);
  other.speaker.store(true);
  SetAudioSessionPlatformForTest(&other);
  EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Bluetooth);
  EXPECT_TRUE(AudioSession::IsSpeakerphoneOn());
  SetAudioSessionPlatformForTest(&platform_);
  EXPECT_EQ(AudioSession::CurrentOutput(), AudioSession::AudioOutput::Earpiece);
  EXPECT_FALSE(AudioSession::IsSpeakerphoneOn());
}

} // namespace
} // namespace pp::media
