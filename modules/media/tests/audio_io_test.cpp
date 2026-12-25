#include "media/AudioIo.h"

#include "media/AudioSession.h"
#include "media/testing/AudioIoRig.h"
#include "media/testing/EmulatedIosPhone.h"
#include "media/testing/FaultDeviceBackend.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace pp::media {
namespace {

// audio-resilience AR011: AudioIo alone — the devices of a session, with no call on top (AudioIoRig): the fault
// backend (B3) and the emulated iPhone (B4) move the devices under it. The call rigs (AudioCallRig, PhoneCallRig)
// check the two halves together.

using namespace std::chrono_literals;
using media_testing::AudioIoRig;
using media_testing::EmulatedIosPhone;
using media_testing::Fault;
using media_testing::FaultAction;
using media_testing::FaultBackendOptions;
using media_testing::FaultDevice;
using media_testing::FaultOp;
using media_testing::FaultScript;
using media_testing::HoldsFor;
using media_testing::IosEnd;
using media_testing::IosRules;
using media_testing::IosTaker;
using media_testing::WaitUntil;

TEST(AudioIoTest, ADuplexSessionGivesTheMicAndFeedsTheSpeaker) {
  FaultScript script;
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); }))
      << "mic " << rig.Client().MicHz() << " played " << script.Played().tone_hz;
  EXPECT_TRUE(HoldsFor([&] { return rig.BothWork(); }));
  const AudioIo::Health health = rig.Io().ReadHealth();
  EXPECT_STREQ(health.audio_io, "sdl");
  EXPECT_TRUE(health.capture_available);
  EXPECT_TRUE(health.capture_device_open);
  EXPECT_FALSE(health.capture_lost);
  EXPECT_FALSE(health.opening);
  EXPECT_TRUE(rig.Io().CaptureAvailable());
  EXPECT_GE(rig.Client().Opened(), 1u);
  EXPECT_FALSE(rig.Client().LastVoice());
  EXPECT_EQ(rig.Client().Packets(CapturedAudio::Kind::NoDevice), 0u);

  rig.Stop();
  EXPECT_FALSE(rig.Io().Running());
  EXPECT_FALSE(rig.Io().ThreadsJoinable());
  EXPECT_TRUE(WaitUntil([&] { return script.Open(FaultDevice::Mic) == 0 && script.Open(FaultDevice::Speaker) == 0; }))
      << "the release closed both devices";
  EXPECT_STREQ(rig.Io().ReadHealth().audio_io, "none");
}

TEST(AudioIoTest, AVoiceProcessingUnitIsTakenWhenThereIsOne) {
  FaultScript script;
  AudioIoRig rig(script, FaultBackendOptions{.voice_pair = true});
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); }));
  EXPECT_STREQ(rig.Io().ReadHealth().audio_io, "vpio");
  EXPECT_TRUE(rig.Client().LastVoice()) << "the call is told the unit suppresses noise itself";
  EXPECT_EQ(script.Open(FaultDevice::Mic), 0) << "no separate mic beside the pair";
  rig.Stop();
  EXPECT_TRUE(WaitUntil([&] { return script.Open(FaultDevice::VoicePair) == 0; }));
}

TEST(AudioIoTest, WithoutAMicTheCallGetsPacedSilenceAndTheSpeakerStillPlays) {
  FaultScript script;
  script.Inject(Fault{FaultDevice::Mic, FaultOp::Open, FaultAction::Fail});
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.SpeakerPlays(); }));
  // The pace is read from the shortest time between two packets, not from a count in a second: a sleep on a loaded
  // machine ends late, never early.
  const auto more_packets = [&rig](const uint64_t more) {
    const uint64_t from = rig.Client().Packets(CapturedAudio::Kind::NoDevice);
    return WaitUntil([&] { return rig.Client().Packets(CapturedAudio::Kind::NoDevice) >= from + more; }, 10s);
  };
  rig.Client().ResetGap();
  EXPECT_TRUE(more_packets(20)) << "silence keeps coming";
  EXPECT_GE(rig.Client().MinGapMs(), 35) << "one silence packet per 40 ms, not as fast as the thread runs";
  EXPECT_EQ(rig.Client().Packets(CapturedAudio::Kind::Mic), 0u);
  EXPECT_FALSE(rig.Io().CaptureAvailable());
  EXPECT_FALSE(rig.Io().ReadHealth().capture_device_open);

  // Not sent (the call has no send path yet): a frame's time (20 ms; Windows' timer rounds it up to 31), not a packet's.
  rig.Client().SetSends(false);
  ASSERT_TRUE(more_packets(2)) << "the last one sent is past";
  rig.Client().ResetGap();
  EXPECT_TRUE(more_packets(20));
  EXPECT_GE(rig.Client().MinGapMs(), 15);
  EXPECT_TRUE(WaitUntil([&] { return rig.Client().MinGapMs() < 35; }, 10s)) << "a frame's pace";
}

TEST(AudioIoTest, AStarvedMicIsReopenedAndComesBack) {
  FaultScript script;
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.MicHeard(); }));
  const uint64_t opens = script.Calls(FaultDevice::Mic, FaultOp::Open);

  const uint64_t starve = script.Inject(Fault{FaultDevice::Mic, FaultOp::Read, FaultAction::Fail});
  EXPECT_TRUE(WaitUntil([&] { return rig.Client().Packets(CapturedAudio::Kind::Starved) > 0; }, 2s))
      << "the call gets silence while the mic gives nothing";
  EXPECT_TRUE(WaitUntil([&] { return script.Calls(FaultDevice::Mic, FaultOp::Open) > opens; }, 4s))
      << "the starved mic was reopened";
  script.Remove(starve);
  // Working that holds begins within the budget (a meter can dip for a window just after the reopen).
  const auto until = std::chrono::steady_clock::now() + 4s;
  bool works = false;
  while (!works && std::chrono::steady_clock::now() < until) {
    works = WaitUntil([&] { return rig.BothWork(); }, 4s) && HoldsFor([&] { return rig.BothWork(); });
  }
  EXPECT_TRUE(works) << "mic heard " << rig.MicHeard() << " speaker plays " << rig.SpeakerPlays();
  EXPECT_FALSE(rig.Io().ReadHealth().capture_lost);
}

TEST(AudioIoTest, AReopenAskedForReopensTheDevices) {
  FaultScript script;
  AudioIoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); }));
  const uint64_t opened = rig.Client().Opened();
  rig.Io().RequestReopen();
  EXPECT_TRUE(WaitUntil([&] { return rig.Client().Opened() > opened; })) << "the io thread reopened";
  EXPECT_TRUE(WaitUntil([&] { return !rig.Io().Reopening() && !rig.Io().ReadHealth().opening; }));
  EXPECT_TRUE(HoldsFor([&] { return rig.BothWork(); }));
}

TEST(AudioIoTest, ARouteChangeRunsOnTheIoThreadWithTheMicClosedFirst) {
  FaultScript script;
  AudioIoRig rig(script, {}, /*closes_before_route=*/1);
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); }));

  std::atomic<bool> ran{false};
  std::atomic<int> mics_open_at_apply{-1};
  std::thread::id apply_thread;
  std::function<void()> apply = [&] {
    apply_thread = std::this_thread::get_id();
    mics_open_at_apply = script.Open(FaultDevice::Mic);
    ran = true;
  };
  ASSERT_TRUE(rig.Io().RequestRouteChange(apply));
  EXPECT_TRUE(WaitUntil([&] { return ran.load(); }));
  EXPECT_TRUE(WaitUntil([&] { return rig.Io().RouteChangeState() == IMediaView::AudioRouteChange::None; }));
  EXPECT_NE(apply_thread, std::this_thread::get_id());
  EXPECT_EQ(mics_open_at_apply.load(), 0) << "the mic closes before the OS route changes";
  EXPECT_TRUE(WaitUntil([&] { return rig.MicHeard(); }));
  EXPECT_TRUE(HoldsFor([&] { return rig.BothWork(); }));
}

TEST(AudioIoTest, ARouteChangeWithNoSessionIsLeftToTheCaller) {
  FaultScript script;
  AudioIoRig rig(script);
  bool ran = false;
  std::function<void()> apply = [&] { ran = true; };
  EXPECT_FALSE(rig.Io().RequestRouteChange(apply));
  ASSERT_TRUE(apply) << "not taken: the caller still has it";
  apply();
  EXPECT_TRUE(ran);
  EXPECT_EQ(rig.Io().RouteChangeState(), IMediaView::AudioRouteChange::None);
}

TEST(AudioIoTest, APlaybackOnlySessionOpensNoMic) {
  FaultScript script;
  AudioIoRig rig(script);
  rig.Start(AudioIo::Spec{.capture = false, .playback = true});
  ASSERT_TRUE(WaitUntil([&] { return rig.SpeakerPlays(); }));
  EXPECT_TRUE(WaitUntil([&] { return rig.Client().Quiet() > 10; })) << "the io thread keeps the frame time";
  EXPECT_EQ(script.Calls(FaultDevice::Mic, FaultOp::Open), 0u);
  EXPECT_EQ(rig.Client().Packets(CapturedAudio::Kind::Mic) + rig.Client().Packets(CapturedAudio::Kind::NoDevice), 0u);
}

TEST(AudioIoTest, ACaptureOnlySessionPlaysNothing) {
  FaultScript script;
  AudioIoRig rig(script);
  rig.Start(AudioIo::Spec{.capture = true, .playback = false});
  ASSERT_TRUE(WaitUntil([&] { return rig.MicHeard(); }));
  EXPECT_EQ(script.Calls(FaultDevice::Speaker, FaultOp::Open), 0u);
  EXPECT_EQ(rig.Client().Mixes(), 0u) << "no playout thread";
}

// I3: a voice-processing unit whose mic keeps starving is given up for the call; separate devices carry it.
TEST(AudioIoTest, AVoiceUnitThatKeepsStarvingFallsBackToSeparateDevices) {
  FaultScript script;
  AudioIoRig rig(script, FaultBackendOptions{.voice_pair = true});
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.MicHeard(); }));
  ASSERT_STREQ(rig.Io().ReadHealth().audio_io, "vpio");

  script.Inject(Fault{FaultDevice::VoicePair, FaultOp::Read, FaultAction::Fail});
  EXPECT_TRUE(WaitUntil([&] { return std::string(rig.Io().ReadHealth().audio_io) == "sdl"; }, 20s))
      << "after three starved reopens";
  EXPECT_TRUE(WaitUntil([&] { return rig.MicHeard(); }, 5s));
  EXPECT_TRUE(HoldsFor([&] { return rig.BothWork(); }));
  EXPECT_FALSE(rig.Client().LastVoice());
}

// The emulated iPhone (B4) under AudioIo alone: a phone call takes the audio; at its end AudioIo has the mic and the
// speaker back. Each "ended" the OS may give (R2).
class AudioIoIosTakeTest : public ::testing::TestWithParam<std::tuple<IosEnd, bool>> {};

TEST_P(AudioIoIosTakeTest, APhoneCallTakesTheDevicesAndTheyComeBack) {
  const auto [end, voice_pair] = GetParam();
  FaultScript script;
  IosRules rules;
  rules.end = end;
  rules.end_late = 1s;
  EmulatedIosPhone phone(script, rules);
  AudioIoRig rig(script, FaultBackendOptions{.voice_pair = voice_pair});
  rig.Start();
  ASSERT_TRUE(WaitUntil([&] { return rig.BothWork(); }));

  ASSERT_TRUE(phone.TakeBegins(IosTaker::PhoneCall));
  EXPECT_TRUE(WaitUntil([&] { return !rig.MicHeard() && !rig.SpeakerPlays(); }, 2s)) << "the units stopped";
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(WaitUntil([&] { return rig.Client().OsPackets() > 0; })) << "the call is told the OS holds the session";

  phone.TakeEnds();
  EXPECT_TRUE(WaitUntil([&] { return rig.BothWork(); }, 3s + (end == IosEnd::Late ? 1s : 0s)))
      << "I1: mic " << rig.Client().MicHz() << " played " << script.Played().tone_hz;
  EXPECT_TRUE(HoldsFor([&] { return rig.BothWork(); }));
  EXPECT_FALSE(AudioSession::IsInterrupted());
  rig.Stop();
  EXPECT_TRUE(phone.Settle());
  EXPECT_FALSE(phone.Read().active) << "the session's end gave the OS session back";
}

INSTANTIATE_TEST_SUITE_P(Ends, AudioIoIosTakeTest,
                         ::testing::Combine(::testing::Values(IosEnd::Ended, IosEnd::Late, IosEnd::Never),
                                            ::testing::Bool()),
                         [](const auto& info) {
                           const char* end = "Never";
                           if (std::get<0>(info.param) == IosEnd::Ended) {
                             end = "Ended";
                           } else if (std::get<0>(info.param) == IosEnd::Late) {
                             end = "Late";
                           }
                           return std::string(end) + (std::get<1>(info.param) ? "_VoicePair" : "_Separate");
                         });

} // namespace
} // namespace pp::media
