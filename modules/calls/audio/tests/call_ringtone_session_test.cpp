#include "calls/audio/CallRingtone.h"
#include "media/AudioSessionPlatform.h"
#include "media/MediaDeviceArbiter.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using namespace std::chrono_literals;

bool WaitFor(const std::function<bool()>& done, std::chrono::milliseconds budget = 3s) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  return done();
}

class FakeSpeaker final : public IAudioEndpoint {
public:
  int Read(void*, int) override { return 0; }
  bool Write(const void*, int) override { return true; }
  int Queued() const override { return 1 << 20; } // "full": the refill loop only idles
  void Clear() override {}
};

class FakeSpeakerBackend final : public IMediaDeviceBackend {
public:
  std::unique_ptr<IAudioEndpoint> OpenAudio(MediaDeviceKind, const AudioDeviceFormat&, const std::function<bool()>&,
                                            std::string*) override {
    return std::make_unique<FakeSpeaker>();
  }
};

/** The session's entry points the tones call, in order; a release takes a while, as the OS's setActive:NO can. */
class RecordingSession final : public AudioSessionPlatform {
public:
  void ActivateForVoip() override { Add("voip"); }
  void Deactivate() override { Add("deactivate", 100ms); }
  void ActivateForRing() override { Add("ring"); }
  void ReleaseRing() override { Add("release_ring", 100ms); }

  std::vector<std::string> Calls() const {
    std::lock_guard lock(mu_);
    return calls_;
  }
  size_t Count() const {
    std::lock_guard lock(mu_);
    return calls_.size();
  }

private:
  void Add(const char* what, const std::chrono::milliseconds takes = 0ms) {
    {
      std::lock_guard lock(mu_);
      calls_.emplace_back(what);
    }
    std::this_thread::sleep_for(takes);
  }

  mutable std::mutex mu_;
  std::vector<std::string> calls_;
};

void PutLe(std::ofstream& out, const uint32_t value, const int bytes) {
  for (int i = 0; i < bytes; ++i) {
    out.put(static_cast<char>((value >> (8 * i)) & 0xFF));
  }
}

/** A short silent 16-bit mono WAV, named after the test (each test runs in a process of its own, in parallel). */
std::string WriteRingWav() {
  const std::string path = ::testing::TempDir() + "call_ringtone_session_test_" +
                           ::testing::UnitTest::GetInstance()->current_test_info()->name() + ".wav";
  std::ofstream out(path, std::ios::binary);
  const uint32_t rate = 8000;
  const uint32_t data_bytes = 1600;
  out << "RIFF";
  PutLe(out, 36 + data_bytes, 4);
  out << "WAVEfmt ";
  PutLe(out, 16, 4);       // fmt chunk size
  PutLe(out, 1, 2);        // PCM
  PutLe(out, 1, 2);        // mono
  PutLe(out, rate, 4);     // sample rate
  PutLe(out, rate * 2, 4); // byte rate
  PutLe(out, 2, 2);        // block align
  PutLe(out, 16, 2);       // bits per sample
  out << "data";
  PutLe(out, data_bytes, 4);
  for (uint32_t i = 0; i < data_bytes; ++i) {
    out.put(0);
  }
  return path;
}

/** The tones take the phone's session through AudioSession, each generation after the one before let it go. */
class CallRingtoneSessionTest : public ::testing::Test {
protected:
  CallRingtoneSessionTest() : devices_(std::make_unique<FakeSpeakerBackend>()) {
    SetAudioSessionPlatformForTest(&session_);
    CallRingtone::SetRingSoundPath(WriteRingWav());
  }
  ~CallRingtoneSessionTest() override {
    (void)devices_.Shutdown(2s);
    CallRingtone::SetRingSoundPath({});
    SetAudioSessionPlatformForTest(nullptr);
  }

  RecordingSession session_;
  MediaDeviceArbiter devices_;
};

TEST_F(CallRingtoneSessionTest, TheRingTakesTheSessionOutLoudAndLetsItGo) {
  CallRingtone ring(CallRingtone::Tone::IncomingRing, devices_);
  ring.Start();
  ASSERT_TRUE(WaitFor([this] { return session_.Count() == 1; }));
  ring.StopAndJoin();
  EXPECT_EQ(session_.Calls(), (std::vector<std::string>{"ring", "release_ring"}));
}

// A ring switched off and on again (the phone's ringer) starts a new worker while the old one still lets the session
// go: the new one takes it only after, so the old one's release never ends the new one's ring.
TEST_F(CallRingtoneSessionTest, ARingSwitchedOffAndOnTakesTheSessionAfterTheOldOneLetItGo) {
  CallRingtone ring(CallRingtone::Tone::IncomingRing, devices_);
  CallRingtone::Output output{.sound = true, .vibrate = false};
  ring.SetOutputPorts({.read = [&output] { return output; }, .vibrate = {}});
  ring.Start();
  ASSERT_TRUE(WaitFor([this] { return session_.Count() == 1; }));
  output.sound = false;
  ring.Refresh();
  output.sound = true;
  ring.Refresh();
  ASSERT_TRUE(WaitFor([this] { return session_.Count() == 3; }));
  ring.StopAndJoin();
  EXPECT_EQ(session_.Calls(), (std::vector<std::string>{"ring", "release_ring", "ring", "release_ring"}));
}

TEST_F(CallRingtoneSessionTest, TheRingbackTakesTheCallsSessionAndReleasesItUnlessHandedOver) {
  {
    CallRingtone ringback(CallRingtone::Tone::OutgoingRingback, devices_);
    ringback.Start();
    ASSERT_TRUE(WaitFor([this] { return session_.Count() == 1; }));
    ringback.StopAndJoin();
  }
  {
    CallRingtone ringback(CallRingtone::Tone::OutgoingRingback, devices_);
    ringback.Start();
    ASSERT_TRUE(WaitFor([this] { return session_.Count() == 3; }));
    ringback.SetReleaseSessionOnStop(false); // the call's media takes the session over
    ringback.StopAndJoin();
  }
  EXPECT_EQ(session_.Calls(), (std::vector<std::string>{"voip", "deactivate", "voip"}));
  EXPECT_FALSE(AudioSession::ToneHoldsSession());
}

} // namespace
} // namespace pp::calls
