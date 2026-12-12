#include "media/testing/FaultDeviceBackend.h"

#include "media/MediaDeviceArbiter.h"
#include "media/MediaEngine.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "media/types/Names.h"

namespace pp::media::media_testing {
namespace {

// audio-resilience B3: the backend the device-fault matrix runs on. These tests hold its own promises — devices that
// behave like real ones until a fault is injected, and each fault doing what it says — so a red case in the matrix is
// the engine's, not the backend's.

using namespace std::chrono_literals;

constexpr AudioDeviceFormat kFormat{48000, 1};
constexpr int kTenMsBytes = 480 * 2;

bool WaitFor(const std::function<bool()>& done, const std::chrono::milliseconds budget = 3s) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(2ms);
  }
  return done();
}

std::unique_ptr<IAudioEndpoint> OpenMic(FaultDeviceBackend& backend, std::string* error = nullptr) {
  return backend.OpenAudio(MediaDeviceKind::Mic, kFormat, [] { return true; }, error);
}

std::unique_ptr<IAudioEndpoint> OpenSpeaker(FaultDeviceBackend& backend) {
  return backend.OpenAudio(MediaDeviceKind::Speaker, kFormat, [] { return true; }, nullptr);
}

/** Reads until `bytes` arrived or 1 s passed; returns what was read. */
std::vector<int16_t> ReadSome(IAudioEndpoint& mic, const int bytes) {
  std::vector<int16_t> pcm(static_cast<size_t>(bytes) / sizeof(int16_t));
  int got = 0;
  const auto deadline = std::chrono::steady_clock::now() + 1s;
  while (got < bytes && std::chrono::steady_clock::now() < deadline) {
    const int n = mic.Read(reinterpret_cast<char*>(pcm.data()) + got, bytes - got);
    if (n < 0) {
      break;
    }
    got += n;
    if (n == 0) {
      std::this_thread::sleep_for(2ms);
    }
  }
  pcm.resize(static_cast<size_t>(got) / sizeof(int16_t));
  return pcm;
}

bool AllZero(const std::vector<int16_t>& pcm) {
  return std::all_of(pcm.begin(), pcm.end(), [](const int16_t s) { return s == 0; });
}

TEST(FaultDeviceBackendTest, WithoutFaultsTheMicGivesAQuietSignalAtItsRate) {
  FaultScript script;
  FaultDeviceBackend backend(script);
  auto mic = OpenMic(backend);
  ASSERT_NE(mic, nullptr);
  EXPECT_EQ(script.Open(FaultDevice::Mic), 1);

  const auto pcm = ReadSome(*mic, kTenMsBytes);
  ASSERT_EQ(pcm.size(), 480u);
  EXPECT_TRUE(std::none_of(pcm.begin(), pcm.end(), [](const int16_t s) { return s == 0; }))
      << "a quiet room is never exact zeros";
  EXPECT_TRUE(std::all_of(pcm.begin(), pcm.end(), [](const int16_t s) { return s >= -200 && s <= 200; }));

  // Paced like a device: no more than the time since the open is worth.
  std::vector<int16_t> big(48000);
  const int burst = mic->Read(big.data(), static_cast<int>(big.size() * sizeof(int16_t)));
  EXPECT_LT(burst, 48000) << "a mic cannot give a second of audio a few milliseconds after its open";

  mic.reset();
  EXPECT_EQ(script.Open(FaultDevice::Mic), 0);
}

TEST(FaultDeviceBackendTest, SilenceGivesExactZerosUntilRemoved) {
  FaultScript script;
  FaultDeviceBackend backend(script);
  auto mic = OpenMic(backend);
  const uint64_t id = script.Inject({FaultDevice::Mic, FaultOp::Read, FaultAction::Silence});
  ASSERT_NE(id, 0u);

  const auto silent = ReadSome(*mic, kTenMsBytes);
  ASSERT_FALSE(silent.empty()) << "a silent mic still gives frames";
  EXPECT_TRUE(AllZero(silent));

  script.Remove(id);
  EXPECT_FALSE(AllZero(ReadSome(*mic, kTenMsBytes)));
}

TEST(FaultDeviceBackendTest, FailRefusesTheOpenAfterTheCallsItSkips) {
  FaultScript script;
  FaultDeviceBackend backend(script);
  ASSERT_NE(script.Inject({FaultDevice::Mic, FaultOp::Open, FaultAction::Fail, /*skip=*/1}), 0u);

  auto first = OpenMic(backend);
  EXPECT_NE(first, nullptr) << "the first open is skipped";
  std::string error;
  auto second = OpenMic(backend, &error);
  EXPECT_EQ(second, nullptr);
  EXPECT_FALSE(error.empty());
  EXPECT_EQ(script.Calls(FaultDevice::Mic, FaultOp::Open), 2u);
  EXPECT_EQ(script.Open(FaultDevice::Mic), 1);
}

TEST(FaultDeviceBackendTest, FailOnReadAndWriteReportsErrors) {
  FaultScript script;
  FaultDeviceBackend backend(script);
  auto mic = OpenMic(backend);
  auto speaker = OpenSpeaker(backend);
  script.Inject({FaultDevice::Mic, FaultOp::Read, FaultAction::Fail});
  script.Inject({FaultDevice::Speaker, FaultOp::Write, FaultAction::Fail});

  int16_t pcm[480] = {};
  EXPECT_LT(mic->Read(pcm, sizeof(pcm)), 0);
  EXPECT_FALSE(speaker->Write(pcm, sizeof(pcm)));
}

TEST(FaultDeviceBackendTest, HangHoldsTheReadUntilRemoved) {
  FaultScript script;
  FaultDeviceBackend backend(script);
  auto mic = OpenMic(backend);
  const uint64_t id = script.Inject({FaultDevice::Mic, FaultOp::Read, FaultAction::Hang});

  std::atomic<bool> returned{false};
  std::thread reader([&] {
    int16_t pcm[480];
    (void)mic->Read(pcm, sizeof(pcm));
    returned = true;
  });
  ASSERT_TRUE(WaitFor([&] { return script.Held(FaultDevice::Mic, FaultOp::Read) == 1; }));
  std::this_thread::sleep_for(50ms);
  EXPECT_FALSE(returned.load()) << "a hung read returned on its own";

  script.Remove(id);
  reader.join();
  EXPECT_TRUE(returned.load());
  EXPECT_EQ(script.Held(FaultDevice::Mic, FaultOp::Read), 0);
}

TEST(FaultDeviceBackendTest, AHungCloseKeepsTheDeviceOpenUntilHealed) {
  FaultScript script;
  FaultDeviceBackend backend(script);
  auto mic = OpenMic(backend);
  script.Inject({FaultDevice::Mic, FaultOp::Close, FaultAction::Hang});

  std::thread closer([&] { mic.reset(); });
  ASSERT_TRUE(WaitFor([&] { return script.Held(FaultDevice::Mic, FaultOp::Close) == 1; }));
  EXPECT_EQ(script.Open(FaultDevice::Mic), 1) << "a close that has not returned has not closed";

  script.Heal();
  closer.join();
  EXPECT_EQ(script.Open(FaultDevice::Mic), 0);
}

TEST(FaultDeviceBackendTest, SlowTakesItsDelayThenWorks) {
  FaultScript script;
  FaultDeviceBackend backend(script);
  script.Inject({FaultDevice::Speaker, FaultOp::Open, FaultAction::Slow, 0, 80ms});

  const auto t0 = std::chrono::steady_clock::now();
  auto speaker = OpenSpeaker(backend);
  EXPECT_GE(std::chrono::steady_clock::now() - t0, 80ms);
  EXPECT_NE(speaker, nullptr);
}

TEST(FaultDeviceBackendTest, TheSpeakerCountsWhatItPlaysAndDrainsAtItsRate) {
  FaultScript script;
  FaultDeviceBackend backend(script);
  auto speaker = OpenSpeaker(backend);

  std::vector<int16_t> pcm(480, 0);
  pcm[0] = 1000;
  pcm[1] = -1000;
  ASSERT_TRUE(speaker->Write(pcm.data(), kTenMsBytes));
  EXPECT_EQ(script.SamplesPlayed(), 480u);
  EXPECT_EQ(script.NonZeroSamplesPlayed(), 2u);
  EXPECT_GT(speaker->Queued(), 0);
  EXPECT_TRUE(WaitFor([&] { return speaker->Queued() == 0; }, 1s)) << "10 ms of audio never drained";

  // A speaker that plays nothing still takes the writes.
  script.Inject({FaultDevice::Speaker, FaultOp::Write, FaultAction::Silence});
  ASSERT_TRUE(speaker->Write(pcm.data(), kTenMsBytes));
  EXPECT_EQ(script.SamplesPlayed(), 480u);
}

TEST(FaultDeviceBackendTest, FaultsThatMakeNoSenseAreRefused) {
  FaultScript script;
  EXPECT_EQ(script.Inject({FaultDevice::Mic, FaultOp::Close, FaultAction::Fail}), 0u);
  EXPECT_EQ(script.Inject({FaultDevice::Speaker, FaultOp::Close, FaultAction::Silence}), 0u);
}

TEST(FaultDeviceBackendTest, SilenceOnOpenGivesASilentEndpointForItsLife) {
  FaultScript script;
  FaultDeviceBackend backend(script);
  const uint64_t id = script.Inject({FaultDevice::Mic, FaultOp::Open, FaultAction::Silence});
  ASSERT_NE(id, 0u);
  auto silent = OpenMic(backend);
  script.Remove(id);
  auto fine = OpenMic(backend);
  EXPECT_TRUE(AllZero(ReadSome(*silent, kTenMsBytes)));
  EXPECT_FALSE(AllZero(ReadSome(*fine, kTenMsBytes)));
}

// An emulated phone stops its units (an interruption): what was open stays dead; a reopen after the start works.
TEST(FaultDeviceBackendTest, StoppedUnitsStayDeadUntilReopened) {
  FaultScript script;
  FaultDeviceBackend backend(script);
  auto before = OpenMic(backend);
  auto speaker = OpenSpeaker(backend);
  ASSERT_FALSE(ReadSome(*before, kTenMsBytes).empty());

  script.StopUnits(UnitDirection::Capture);
  script.StopUnits(UnitDirection::Playback);
  EXPECT_TRUE(ReadSome(*before, kTenMsBytes).empty()) << "a stopped unit captured";
  auto during = OpenMic(backend);
  EXPECT_TRUE(ReadSome(*during, kTenMsBytes).empty());
  std::vector<int16_t> pcm(480, 1000);
  const uint64_t played = script.SamplesPlayed();
  EXPECT_TRUE(speaker->Write(pcm.data(), kTenMsBytes));
  EXPECT_EQ(script.SamplesPlayed(), played) << "a stopped unit played";

  script.StartUnits(UnitDirection::Capture);
  EXPECT_TRUE(ReadSome(*before, kTenMsBytes).empty()) << "a unit open across the stop came back by itself";
  EXPECT_TRUE(ReadSome(*during, kTenMsBytes).empty());
  auto after = OpenMic(backend);
  EXPECT_FALSE(ReadSome(*after, kTenMsBytes).empty());
}

TEST(FaultDeviceBackendTest, TheVoicePairIsUnsupportedUnlessAsked) {
  FaultScript script;
  FaultDeviceBackend plain(script);
  std::string error;
  EXPECT_EQ(plain.OpenVoiceDuplex(kFormat, &error).mic, nullptr);
  EXPECT_EQ(error, "unsupported");

  FaultDeviceBackend with_pair(script, FaultBackendOptions{true});
  VoiceDuplexEndpoints pair = with_pair.OpenVoiceDuplex(kFormat, nullptr);
  ASSERT_NE(pair.mic, nullptr);
  ASSERT_NE(pair.speaker, nullptr);
  EXPECT_NE(pair.mic->VoiceProcessing(), nullptr);
  EXPECT_EQ(pair.mic->VoiceProcessing(), pair.speaker->VoiceProcessing()) << "one unit behind both halves";
  EXPECT_FALSE(ReadSome(*pair.mic, kTenMsBytes).empty());
  EXPECT_EQ(script.Open(FaultDevice::VoicePair), 1);

  pair.mic.reset();
  EXPECT_EQ(script.Open(FaultDevice::VoicePair), 1) << "the unit closes with its last half";
  pair.speaker.reset();
  EXPECT_EQ(script.Open(FaultDevice::VoicePair), 0);
}

TEST(FaultDeviceBackendTest, AMicSignalSetByTheTestReachesTheReads) {
  FaultScript script;
  script.SetMicSignal([](int16_t* pcm, const int samples, int, uint64_t) { std::fill(pcm, pcm + samples, 7); });
  FaultDeviceBackend backend(script);
  auto mic = OpenMic(backend);
  const auto pcm = ReadSome(*mic, kTenMsBytes);
  ASSERT_FALSE(pcm.empty());
  EXPECT_TRUE(std::all_of(pcm.begin(), pcm.end(), [](const int16_t s) { return s == 7; }));
}

// The engine runs on the backend as on a device: a call takes the mic and the speaker, reads the mic, and gives both
// back when it ends (I4's read-out: nothing open after the call).
void ExpectACallTakesAndReturnsTheDevices(const FaultBackendOptions options) {
  FaultScript script;
  MediaDeviceArbiter devices(std::make_unique<FaultDeviceBackend>(script, options));
  MediaEngine engine(devices);
  const FaultDevice mic = options.voice_pair ? FaultDevice::VoicePair : FaultDevice::Mic;

  auto started = engine.StartDuplex("call:fault-backend", [](const MediaEngine::MediaPacket&) {});
  ASSERT_TRUE(started) << (started ? "" : started.error().message);
  EXPECT_TRUE(WaitFor([&] { return script.Calls(mic, FaultOp::Read) > 10; })) << "the engine never read the mic";
  if (!options.voice_pair) {
    EXPECT_EQ(script.Open(FaultDevice::Speaker), 1);
  }

  engine.Stop();
  ASSERT_TRUE(engine.WaitForRetiredSessions(5s));
  EXPECT_TRUE(WaitFor([&] {
    return script.Open(FaultDevice::Mic) == 0 && script.Open(FaultDevice::Speaker) == 0 &&
           script.Open(FaultDevice::VoicePair) == 0;
  })) << "a device stayed open after the call";
}

TEST(FaultDeviceBackendTest, ACallTakesAndReturnsSeparateDevices) {
  ExpectACallTakesAndReturnsTheDevices(FaultBackendOptions{false});
}

TEST(FaultDeviceBackendTest, ACallTakesAndReturnsTheVoicePair) {
  ExpectACallTakesAndReturnsTheDevices(FaultBackendOptions{true});
}

} // namespace
} // namespace pp::media::media_testing
