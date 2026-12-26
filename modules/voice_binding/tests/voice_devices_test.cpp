// Voice messages through the media device arbiter, over a fake backend: a call and a voice message exclude each other.
#include "voice_binding/VoiceDevices.h"

#include "messaging/testing/voice_test_support.h"
#include "voice_binding/testing/fake_device_backend.h"

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "voice_binding/types/Names.h"

namespace pp::voice_binding {
namespace {

using namespace std::chrono_literals;
using namespace messaging::voice_test;
using voice_test::FakeBackend;

VoiceRecorderConfig ConfigIn(const TempDir& dir, const int max_seconds = 120) {
  VoiceRecorderConfig config;
  config.max_seconds = max_seconds;
  config.out_dir = (dir.path / "voice-rec").string();
  return config;
}

AudioLeaseRequest Lease(const MediaDeviceKind kind, const std::string& holder) {
  AudioLeaseRequest request;
  request.kind = kind;
  request.holder = holder;
  request.format = AudioDeviceFormat{48000, 1};
  return request;
}

TEST(VoicePlayerArbiter, ACallInProgressRefusesPlayback) {
  TempDir dir;
  const std::string path = MakeVoiceFile(dir, 1500);
  MediaDeviceArbiter arbiter(std::make_unique<FakeBackend>());
  auto call_speaker = arbiter.AcquireAudio(Lease(MediaDeviceKind::Speaker, "call-1"));
  auto call_mic = arbiter.AcquireAudio(Lease(MediaDeviceKind::Mic, "call-1"));
  ASSERT_TRUE(call_speaker);
  ASSERT_TRUE(call_mic);
  PlayerProbe probe;
  VoicePlayer player([&arbiter]() { return CreateArbiterVoicePlaybackSink(arbiter); }, probe.Callbacks());
  player.Play("m", path, 120);
  ASSERT_TRUE(WaitFor([&] { return probe.Count() == 1; }));
  EXPECT_EQ(probe.At(0).second, VoicePlayEnd::Busy);
  EXPECT_EQ(arbiter.Holders(MediaDeviceKind::Speaker), std::vector<std::string>{"call-1"}); // we took nothing
}

TEST(VoicePlayerArbiter, APlayingClipTakesThenFreesTheSpeaker) {
  TempDir dir;
  const std::string path = MakeVoiceFile(dir, 1500);
  MediaDeviceArbiter arbiter(std::make_unique<FakeBackend>());
  PlayerProbe probe;
  VoicePlayer player([&arbiter]() { return CreateArbiterVoicePlaybackSink(arbiter); }, probe.Callbacks());
  player.Play("m", path, 120);
  ASSERT_TRUE(WaitFor([&] { return probe.Count() == 1; }, 10s));
  EXPECT_EQ(probe.At(0).second, VoicePlayEnd::Finished);
  EXPECT_TRUE(arbiter.Holders(MediaDeviceKind::Speaker).empty());
}

TEST(VoicePlayerArbiter, ARingingCallStopsAClipThatIsPlaying) {
  TempDir dir;
  const std::string path = MakeVoiceFile(dir, 2000);
  // A speaker that keeps its queue: the clip is still playing when the ringtone arrives.
  class FullSpeaker final : public IAudioEndpoint {
  public:
    int Read(void*, int) override { return 0; }
    bool Write(const void*, int) override { return true; }
    int Queued() const override { return 1 << 20; }
    void Clear() override {}
  };
  class FullBackend final : public IMediaDeviceBackend {
  public:
    std::unique_ptr<IAudioEndpoint> OpenAudio(MediaDeviceKind, const AudioDeviceFormat&, const std::function<bool()>&,
                                              std::string*) override {
      return std::make_unique<FullSpeaker>();
    }
  };
  MediaDeviceArbiter arbiter(std::make_unique<FullBackend>());
  PlayerProbe probe;
  VoicePlayer player([&arbiter]() { return CreateArbiterVoicePlaybackSink(arbiter); }, probe.Callbacks());
  player.Play("m", path, 120);
  ASSERT_TRUE(WaitFor([&] { return arbiter.Holders(MediaDeviceKind::Speaker).size() == 1; }));
  auto ring = arbiter.AcquireAudio(Lease(MediaDeviceKind::Speaker, "ringtone"));
  ASSERT_TRUE(ring);
  ASSERT_TRUE(WaitFor([&] { return probe.Count() == 1; }));
  EXPECT_EQ(probe.At(0).second, VoicePlayEnd::Interrupted);
}

TEST(VoicePlayerArbiter, ARecordingInProgressRefusesPlayback) {
  TempDir dir;
  const std::string path = MakeVoiceFile(dir, 1500);
  MediaDeviceArbiter arbiter(std::make_unique<FakeBackend>());
  auto mic = arbiter.AcquireAudio(Lease(MediaDeviceKind::Mic, kVoiceRecorderHolder));
  ASSERT_TRUE(mic);
  PlayerProbe probe;
  VoicePlayer player([&arbiter]() { return CreateArbiterVoicePlaybackSink(arbiter); }, probe.Callbacks());
  player.Play("m", path, 120);
  ASSERT_TRUE(WaitFor([&] { return probe.Count() == 1; }));
  EXPECT_EQ(probe.At(0).second, VoicePlayEnd::Busy);
}

TEST(VoiceRecorderArbiter, ARunningCallRefusesTheMicrophoneAndNothingIsRecorded) {
  TempDir dir;
  MediaDeviceArbiter arbiter(std::make_unique<FakeBackend>());
  AudioLeaseRequest call;
  call.kind = MediaDeviceKind::Mic;
  call.holder = "call-1";
  call.format = AudioDeviceFormat{48000, 1};
  auto call_mic = arbiter.AcquireAudio(call);
  ASSERT_TRUE(call_mic);

  RecorderProbe probe;
  VoiceRecorder recorder([&arbiter]() { return CreateArbiterVoiceCaptureSource(arbiter); }, probe.Callbacks());
  ASSERT_TRUE(recorder.Start(ConfigIn(dir)));
  ASSERT_TRUE(WaitFor([&] { return probe.Done(); }));
  EXPECT_EQ(probe.Get().end, VoiceEnd::Busy);
  EXPECT_NE(probe.Get().error.find("call-1"), std::string::npos);
  EXPECT_EQ(dir.FileCount(), 0u);
}

TEST(VoiceRecorderArbiter, ARecordingHoldsTheMicrophoneAgainstACallUntilItEnds) {
  TempDir dir;
  MediaDeviceArbiter arbiter(std::make_unique<FakeBackend>());
  auto source = CreateArbiterVoiceCaptureSource(arbiter);
  ASSERT_TRUE(source->Open([] { return true; }));
  EXPECT_EQ(arbiter.Holders(MediaDeviceKind::Mic), std::vector<std::string>{kVoiceRecorderHolder});

  AudioLeaseRequest call;
  call.kind = MediaDeviceKind::Mic;
  call.holder = "call-2";
  call.format = AudioDeviceFormat{48000, 1};
  EXPECT_FALSE(arbiter.AcquireAudio(call)); // exclusive: the call cannot take it from the recording
  source->Close();
  EXPECT_TRUE(arbiter.AcquireAudio(call)); // freed at the end
}

TEST(VoiceRecorderArbiter, ARingingCallInterruptsButOurOwnPlayerDoesNot) {
  MediaDeviceArbiter arbiter(std::make_unique<FakeBackend>());
  auto source = CreateArbiterVoiceCaptureSource(arbiter);
  ASSERT_TRUE(source->Open([] { return true; }));
  EXPECT_EQ(source->InterruptedBy(), "");

  AudioLeaseRequest player;
  player.kind = MediaDeviceKind::Speaker;
  player.holder = kVoicePlayerHolder;
  player.format = AudioDeviceFormat{48000, 1};
  auto own = arbiter.AcquireAudio(player);
  ASSERT_TRUE(own);
  EXPECT_EQ(source->InterruptedBy(), "");

  AudioLeaseRequest ring;
  ring.kind = MediaDeviceKind::Speaker;
  ring.holder = "ringtone";
  ring.format = AudioDeviceFormat{48000, 1};
  auto ringing = arbiter.AcquireAudio(ring);
  ASSERT_TRUE(ringing);
  EXPECT_EQ(source->InterruptedBy(), "ringtone");
}

TEST(VoiceRecorderArbiter, RecordsFromTheArbiterMicrophoneUpToTheLimit) {
  TempDir dir;
  MediaDeviceArbiter arbiter(std::make_unique<FakeBackend>());
  RecorderProbe probe;
  VoiceRecorder recorder([&arbiter]() { return CreateArbiterVoiceCaptureSource(arbiter); }, probe.Callbacks());
  ASSERT_TRUE(recorder.Start(ConfigIn(dir, 1)));
  ASSERT_TRUE(WaitFor([&] { return probe.Done(); }));
  EXPECT_EQ(probe.Get().end, VoiceEnd::LimitReached);
  EXPECT_EQ(probe.Get().duration_ms, 1000);
  EXPECT_TRUE(arbiter.Holders(MediaDeviceKind::Mic).empty()); // released
}

// What the app asks before it offers to record or play: a call's or a ringtone's hold blocks, a voice message's own does not.
TEST(VoiceDevices, OnlySomeoneElsesHoldBlocksAVoiceMessage) {
  MediaDeviceArbiter arbiter(std::make_unique<FakeBackend>());
  EXPECT_EQ(VoiceDeviceBlockedBy(arbiter), "");
  auto mic = arbiter.AcquireAudio(Lease(MediaDeviceKind::Mic, kVoiceRecorderHolder));
  auto speaker = arbiter.AcquireAudio(Lease(MediaDeviceKind::Speaker, kVoicePlayerHolder));
  ASSERT_TRUE(mic && speaker);
  EXPECT_EQ(VoiceDeviceBlockedBy(arbiter), "");
  auto ring = arbiter.AcquireAudio(Lease(MediaDeviceKind::Speaker, "ringtone"));
  ASSERT_TRUE(ring);
  EXPECT_EQ(VoiceDeviceBlockedBy(arbiter), "ringtone");
}

} // namespace
} // namespace pp::voice_binding
