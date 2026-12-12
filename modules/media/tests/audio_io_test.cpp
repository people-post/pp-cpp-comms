#include "media/AudioIo.h"

#include "media/AudioSession.h"
#include "media/HearingMeter.h"
#include "media/MediaDeviceArbiter.h"
#include "media/testing/EmulatedIosPhone.h"
#include "media/testing/FaultDeviceBackend.h"
#include "common/Utilities.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <thread>

namespace pp::media {
namespace {

// audio-resilience AR011: AudioIo alone — the devices of a session, with no call on top. The client stands in for the
// call: it hears what the mic gives it and mixes a tone for the speaker; the fault backend (B3) and the emulated phone
// (B4) move the devices under it. The call rigs (AudioCallRig, PhoneCallRig) check the two halves together.

using namespace std::chrono_literals;
using media_testing::EmulatedIosPhone;
using media_testing::Fault;
using media_testing::FaultAction;
using media_testing::FaultBackendOptions;
using media_testing::FaultDevice;
using media_testing::FaultDeviceBackend;
using media_testing::FaultOp;
using media_testing::FaultScript;
using media_testing::IosEnd;
using media_testing::IosRules;
using media_testing::IosTaker;

/** The mic's tone and the one the client plays. */
constexpr int kMicHz = kHearingToneHz[0];
constexpr int kPlayHz = kHearingToneHz[1];

bool WaitFor(const std::function<bool()>& done, const std::chrono::milliseconds budget = 3s) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(5ms);
  }
  return done();
}

/** True for all of `span` (checked every 20 ms). */
bool Holds(const std::function<bool()>& ok, const std::chrono::milliseconds span = 1500ms) {
  const auto deadline = std::chrono::steady_clock::now() + span;
  while (std::chrono::steady_clock::now() < deadline) {
    if (!ok()) {
      return false;
    }
    std::this_thread::sleep_for(20ms);
  }
  return ok();
}

/** The call's side: hears the mic (any packet, silence too) and plays kPlayHz. */
class ToneClient final : public AudioIoClient {
public:
  bool OnCaptured(const CapturedAudio& audio) override {
    const int64_t now = util::MonotonicNowMs();
    std::lock_guard lock(mu_);
    ++packets_[static_cast<size_t>(audio.kind)];
    if (audio.os_has_session) {
      ++os_packets_;
    }
    last_voice_ = audio.voice;
    meter_.Feed(audio.pcm, static_cast<size_t>(audio_io::kPacketSamples), now);
    fed_ms_ = now;
    return send_.load();
  }
  void OnCaptureQuiet() override { quiet_.fetch_add(1); }
  void OnCaptureOpened() override { opened_.fetch_add(1); }
  int MixPlayout(const int slots, const bool has_output, const bool voice_out, int16_t* frames) override {
    (void)has_output;
    (void)voice_out;
    constexpr double kStep = 2.0 * std::numbers::pi * kPlayHz / audio_io::kSampleRate;
    for (int i = 0; i < slots * audio_io::kFrameSamples; ++i) {
      frames[i] = static_cast<int16_t>(0.2 * 32767.0 * std::sin(kStep * static_cast<double>(phase_++)));
    }
    mixes_.fetch_add(1);
    return slots;
  }

  /** The tone the mic gives now (0: none, or no capture for longer than the meter's hold). */
  int MicHz() const {
    std::lock_guard lock(mu_);
    return util::MonotonicNowMs() - fed_ms_ > HearingMeter::kHoldMs ? 0 : meter_.Read().tone_hz;
  }
  uint64_t Packets(const CapturedAudio::Kind kind) const {
    std::lock_guard lock(mu_);
    return packets_[static_cast<size_t>(kind)];
  }
  uint64_t OsPackets() const {
    std::lock_guard lock(mu_);
    return os_packets_;
  }
  bool LastVoice() const {
    std::lock_guard lock(mu_);
    return last_voice_;
  }
  uint64_t Quiet() const { return quiet_.load(); }
  uint64_t Opened() const { return opened_.load(); }
  uint64_t Mixes() const { return mixes_.load(); }
  /** Whether a silence packet counts as sent (then AudioIo paces it). */
  void SetSends(const bool sends) { send_.store(sends); }

private:
  mutable std::mutex mu_;
  HearingMeter meter_;
  int64_t fed_ms_ = 0;
  std::array<uint64_t, 3> packets_{};
  uint64_t os_packets_ = 0;
  bool last_voice_ = false;
  std::atomic<bool> send_{true};
  std::atomic<uint64_t> quiet_{0};
  std::atomic<uint64_t> opened_{0};
  std::atomic<uint64_t> mixes_{0};
  uint64_t phase_ = 0; // playout thread only
};

/** AudioIo on the fault backend, driven as the engine drives it (start, interruption's end, stop). */
class IoRig {
public:
  explicit IoRig(FaultScript& script, const FaultBackendOptions options = {}, const int closes_before_route = -1)
      : script_(script),
        devices_(std::make_unique<FaultDeviceBackend>(script, options)),
        closes_before_route_(closes_before_route),
        io_(AudioIo::Options{&devices_, nullptr, &closes_before_route_}, client_) {
    script_.SetMicSignal(media_testing::Tone(kMicHz));
    // As the engine: an OS interruption's end reopens (and tries the voice pair again).
    handler_ = AudioSession::AddInterruptionEndedHandler([this] {
      if (io_.Running()) {
        io_.RequestReopen(/*retry_voice=*/true);
      }
    });
  }
  ~IoRig() {
    AudioSession::RemoveInterruptionEndedHandler(handler_);
    Stop();
  }
  IoRig(const IoRig&) = delete;
  IoRig& operator=(const IoRig&) = delete;

  void Start(const AudioIo::Spec spec = {}) {
    io_.Start(spec, "call:io");
    started_ = true;
  }
  /** As a session's end: stop, join, release the devices, then the OS session. */
  void Stop() {
    if (!started_) {
      return;
    }
    started_ = false;
    const uint64_t seen = AudioIo::SessionGeneration();
    io_.SignalStop();
    io_.JoinIo("test stop");
    io_.JoinPlayout("test stop");
    io_.Release();
    io_.DrainBeforeRouteReset();
    AudioIo::ReleaseSessionIfUnchanged(seen);
  }

  AudioIo& Io() { return io_; }
  ToneClient& Client() { return client_; }
  /** The client gets the mic's tone. */
  bool MicHeard() const { return client_.MicHz() == kMicHz; }
  /** The speaker plays the client's tone. */
  bool SpeakerPlays() const { return script_.Played().tone_hz == kPlayHz; }
  bool BothWork() const { return MicHeard() && SpeakerPlays(); }

private:
  FaultScript& script_;
  MediaDeviceArbiter devices_;
  std::atomic<int> closes_before_route_;
  ToneClient client_;
  AudioIo io_;
  AudioSession::InterruptionHandlerId handler_ = 0;
  bool started_ = false;
};

TEST(AudioIoTest, ADuplexSessionGivesTheMicAndFeedsTheSpeaker) {
  FaultScript script;
  IoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitFor([&] { return rig.BothWork(); }))
      << "mic " << rig.Client().MicHz() << " played " << script.Played().tone_hz;
  EXPECT_TRUE(Holds([&] { return rig.BothWork(); }));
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
  EXPECT_TRUE(WaitFor([&] { return script.Open(FaultDevice::Mic) == 0 && script.Open(FaultDevice::Speaker) == 0; }))
      << "the release closed both devices";
  EXPECT_STREQ(rig.Io().ReadHealth().audio_io, "none");
}

TEST(AudioIoTest, AVoiceProcessingUnitIsTakenWhenThereIsOne) {
  FaultScript script;
  IoRig rig(script, FaultBackendOptions{.voice_pair = true});
  rig.Start();
  ASSERT_TRUE(WaitFor([&] { return rig.BothWork(); }));
  EXPECT_STREQ(rig.Io().ReadHealth().audio_io, "vpio");
  EXPECT_TRUE(rig.Client().LastVoice()) << "the call is told the unit suppresses noise itself";
  EXPECT_EQ(script.Open(FaultDevice::Mic), 0) << "no separate mic beside the pair";
  rig.Stop();
  EXPECT_TRUE(WaitFor([&] { return script.Open(FaultDevice::VoicePair) == 0; }));
}

TEST(AudioIoTest, WithoutAMicTheCallGetsPacedSilenceAndTheSpeakerStillPlays) {
  FaultScript script;
  script.Inject(Fault{FaultDevice::Mic, FaultOp::Open, FaultAction::Fail});
  IoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitFor([&] { return rig.SpeakerPlays(); }));
  const uint64_t from = rig.Client().Packets(CapturedAudio::Kind::NoDevice);
  std::this_thread::sleep_for(1s);
  const uint64_t sent = rig.Client().Packets(CapturedAudio::Kind::NoDevice) - from;
  EXPECT_GE(sent, 20u) << "one silence packet per 40 ms";
  EXPECT_LE(sent, 27u) << "paced, not as fast as the thread runs";
  EXPECT_EQ(rig.Client().Packets(CapturedAudio::Kind::Mic), 0u);
  EXPECT_FALSE(rig.Io().CaptureAvailable());
  EXPECT_FALSE(rig.Io().ReadHealth().capture_device_open);

  // Not sent (the call has no send path yet): a frame's time, not a packet's.
  rig.Client().SetSends(false);
  std::this_thread::sleep_for(100ms);
  const uint64_t unsent_from = rig.Client().Packets(CapturedAudio::Kind::NoDevice);
  std::this_thread::sleep_for(1s);
  EXPECT_GE(rig.Client().Packets(CapturedAudio::Kind::NoDevice) - unsent_from, 40u);
}

TEST(AudioIoTest, AStarvedMicIsReopenedAndComesBack) {
  FaultScript script;
  IoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitFor([&] { return rig.MicHeard(); }));
  const uint64_t opens = script.Calls(FaultDevice::Mic, FaultOp::Open);

  const uint64_t starve = script.Inject(Fault{FaultDevice::Mic, FaultOp::Read, FaultAction::Fail});
  EXPECT_TRUE(WaitFor([&] { return rig.Client().Packets(CapturedAudio::Kind::Starved) > 0; }, 2s))
      << "the call gets silence while the mic gives nothing";
  EXPECT_TRUE(WaitFor([&] { return script.Calls(FaultDevice::Mic, FaultOp::Open) > opens; }, 4s))
      << "the starved mic was reopened";
  script.Remove(starve);
  EXPECT_TRUE(WaitFor([&] { return rig.MicHeard(); }, 4s));
  EXPECT_TRUE(Holds([&] { return rig.BothWork(); }));
  EXPECT_FALSE(rig.Io().ReadHealth().capture_lost);
}

TEST(AudioIoTest, AReopenAskedForReopensTheDevices) {
  FaultScript script;
  IoRig rig(script);
  rig.Start();
  ASSERT_TRUE(WaitFor([&] { return rig.BothWork(); }));
  const uint64_t opened = rig.Client().Opened();
  rig.Io().RequestReopen();
  EXPECT_TRUE(WaitFor([&] { return rig.Client().Opened() > opened; })) << "the io thread reopened";
  EXPECT_TRUE(WaitFor([&] { return !rig.Io().Reopening() && !rig.Io().ReadHealth().opening; }));
  EXPECT_TRUE(Holds([&] { return rig.BothWork(); }));
}

TEST(AudioIoTest, ARouteChangeRunsOnTheIoThreadWithTheMicClosedFirst) {
  FaultScript script;
  IoRig rig(script, {}, /*closes_before_route=*/1);
  rig.Start();
  ASSERT_TRUE(WaitFor([&] { return rig.BothWork(); }));

  std::atomic<bool> ran{false};
  std::atomic<int> mics_open_at_apply{-1};
  std::thread::id apply_thread;
  std::function<void()> apply = [&] {
    apply_thread = std::this_thread::get_id();
    mics_open_at_apply = script.Open(FaultDevice::Mic);
    ran = true;
  };
  ASSERT_TRUE(rig.Io().RequestRouteChange(apply));
  EXPECT_TRUE(WaitFor([&] { return ran.load(); }));
  EXPECT_TRUE(WaitFor([&] { return rig.Io().RouteChangeState() == IMediaView::AudioRouteChange::None; }));
  EXPECT_NE(apply_thread, std::this_thread::get_id());
  EXPECT_EQ(mics_open_at_apply.load(), 0) << "the mic closes before the OS route changes";
  EXPECT_TRUE(WaitFor([&] { return rig.MicHeard(); }));
  EXPECT_TRUE(Holds([&] { return rig.BothWork(); }));
}

TEST(AudioIoTest, ARouteChangeWithNoSessionIsLeftToTheCaller) {
  FaultScript script;
  IoRig rig(script);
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
  IoRig rig(script);
  rig.Start(AudioIo::Spec{.capture = false, .playback = true});
  ASSERT_TRUE(WaitFor([&] { return rig.SpeakerPlays(); }));
  EXPECT_TRUE(WaitFor([&] { return rig.Client().Quiet() > 10; })) << "the io thread keeps the frame time";
  EXPECT_EQ(script.Calls(FaultDevice::Mic, FaultOp::Open), 0u);
  EXPECT_EQ(rig.Client().Packets(CapturedAudio::Kind::Mic) + rig.Client().Packets(CapturedAudio::Kind::NoDevice), 0u);
}

TEST(AudioIoTest, ACaptureOnlySessionPlaysNothing) {
  FaultScript script;
  IoRig rig(script);
  rig.Start(AudioIo::Spec{.capture = true, .playback = false});
  ASSERT_TRUE(WaitFor([&] { return rig.MicHeard(); }));
  EXPECT_EQ(script.Calls(FaultDevice::Speaker, FaultOp::Open), 0u);
  EXPECT_EQ(rig.Client().Mixes(), 0u) << "no playout thread";
}

// I3: a voice-processing unit whose mic keeps starving is given up for the call; separate devices carry it.
TEST(AudioIoTest, AVoiceUnitThatKeepsStarvingFallsBackToSeparateDevices) {
  FaultScript script;
  IoRig rig(script, FaultBackendOptions{.voice_pair = true});
  rig.Start();
  ASSERT_TRUE(WaitFor([&] { return rig.MicHeard(); }));
  ASSERT_STREQ(rig.Io().ReadHealth().audio_io, "vpio");

  script.Inject(Fault{FaultDevice::VoicePair, FaultOp::Read, FaultAction::Fail});
  EXPECT_TRUE(WaitFor([&] { return std::string(rig.Io().ReadHealth().audio_io) == "sdl"; }, 20s))
      << "after three starved reopens";
  EXPECT_TRUE(WaitFor([&] { return rig.MicHeard(); }, 5s));
  EXPECT_TRUE(Holds([&] { return rig.BothWork(); }));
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
  IoRig rig(script, FaultBackendOptions{.voice_pair = voice_pair});
  rig.Start();
  ASSERT_TRUE(WaitFor([&] { return rig.BothWork(); }));

  ASSERT_TRUE(phone.TakeBegins(IosTaker::PhoneCall));
  EXPECT_TRUE(WaitFor([&] { return !rig.MicHeard() && !rig.SpeakerPlays(); }, 2s)) << "the units stopped";
  EXPECT_TRUE(phone.Settle());
  EXPECT_TRUE(WaitFor([&] { return rig.Client().OsPackets() > 0; })) << "the call is told the OS holds the session";

  phone.TakeEnds();
  EXPECT_TRUE(WaitFor([&] { return rig.BothWork(); }, 3s + (end == IosEnd::Late ? 1s : 0s)))
      << "I1: mic " << rig.Client().MicHz() << " played " << script.Played().tone_hz;
  EXPECT_TRUE(Holds([&] { return rig.BothWork(); }));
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
