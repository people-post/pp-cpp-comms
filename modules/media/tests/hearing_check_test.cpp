#include "media/HearingMeter.h"
#include "media/testing/AudioCallRig.h"
#include "media/testing/FaultDeviceBackend.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <vector>
#include "media/types/Names.h"

namespace pp::media {
namespace {

// audio-resilience B1 (AR003): "the other side hears me" is measured — a tone per participant, read in what the other
// side plays — never inferred from packets, which flow just as well on a call nobody can hear.

using namespace std::chrono_literals;
using media_testing::AudioCallRig;
using media_testing::Fault;
using media_testing::FaultAction;
using media_testing::FaultDevice;
using media_testing::FaultOp;

std::vector<int16_t> Render(const media_testing::MicSignal& signal, const int ms, const uint64_t first = 0) {
  std::vector<int16_t> pcm(static_cast<size_t>(48 * ms));
  signal(pcm.data(), static_cast<int>(pcm.size()), 48000, first);
  return pcm;
}

HearingMeter::Reading Meter(const std::vector<int16_t>& pcm, const int64_t start_ms = 1000) {
  HearingMeter meter;
  for (size_t at = 0; at < pcm.size(); at += 960) { // 20 ms slots, as played
    const size_t n = std::min<size_t>(960, pcm.size() - at);
    meter.Feed(pcm.data() + at, n, start_ms + static_cast<int64_t>(at / 48));
  }
  return meter.Read(start_ms + static_cast<int64_t>(pcm.size() / 48));
}

TEST(HearingMeterTest, EachParticipantsToneIsToldApart) {
  for (const int hz : kHearingToneHz) {
    EXPECT_EQ(Meter(Render(media_testing::Tone(hz), 300)).tone_hz, hz) << hz;
  }
}

TEST(HearingMeterTest, ARoomSilenceAndAMixAreNoTone) {
  EXPECT_EQ(Meter(Render(media_testing::RoomNoise(), 500)).tone_hz, 0);
  EXPECT_EQ(Meter(std::vector<int16_t>(48 * 500, 0)).tone_hz, 0);
  // Two participants at once: neither holds most of the energy.
  auto a = Render(media_testing::Tone(440), 500);
  const auto b = Render(media_testing::Tone(920), 500);
  for (size_t i = 0; i < a.size(); ++i) {
    a[i] = static_cast<int16_t>((a[i] / 2) + (b[i] / 2));
  }
  EXPECT_EQ(Meter(a).tone_hz, 0);
}

TEST(HearingMeterTest, AFaintToneIsNotHeard) {
  EXPECT_EQ(Meter(Render(media_testing::Tone(560, 0.0005), 500)).tone_hz, 0);
}

TEST(HearingMeterTest, TheToneIsHeldOverAShortGapAndDroppedAfterALongOne) {
  HearingMeter meter;
  const auto tone = Render(media_testing::Tone(680), 300);
  const std::vector<int16_t> quiet(48 * 300, 0);
  meter.Feed(tone.data(), tone.size(), 1000);
  ASSERT_EQ(meter.Read(1000).tone_hz, 680);
  const int64_t heard_since = meter.Read(1000).since_ms;
  meter.Feed(quiet.data(), quiet.size(), 1300); // under kHoldMs
  EXPECT_EQ(meter.Read(1300).tone_hz, 680);
  EXPECT_EQ(meter.Read(1300).since_ms, heard_since);
  meter.Feed(quiet.data(), quiet.size(), 2000);
  meter.Feed(quiet.data(), quiet.size(), 2400);
  EXPECT_EQ(meter.Read(2400).tone_hz, 0);
}

// Read before anything new is fed: the clock alone ends what was heard before the audio stopped.
TEST(HearingMeterTest, AToneIsNotHeardOnceNothingWasFedForTheHold) {
  HearingMeter meter;
  const auto tone = Render(media_testing::Tone(680), 300);
  meter.Feed(tone.data(), tone.size(), 1000);
  EXPECT_EQ(meter.Read(1000 + HearingMeter::kHoldMs - 1).tone_hz, 680);
  const HearingMeter::Reading after = meter.Read(1000 + HearingMeter::kHoldMs);
  EXPECT_EQ(after.tone_hz, 0);
  EXPECT_EQ(after.since_ms, 1000 + HearingMeter::kHoldMs);
  // The next audio's first slot says the same of it.
  meter.Feed(tone.data(), 960, 4000);
  EXPECT_EQ(meter.Read(4000).tone_hz, 0);
  EXPECT_EQ(meter.Read(4000).since_ms, after.since_ms);
}

// Nothing fed for longer than the hold (a mic that gave nothing, packets that stopped) is a gap: the tone heard before
// it is not read again when audio resumes; only a fresh window can say it is heard.
TEST(HearingMeterTest, AToneIsNotHeardAgainAfterAGapUntilAFreshWindowCarriesIt) {
  HearingMeter meter;
  const auto tone = Render(media_testing::Tone(680), 300);
  for (size_t at = 0; at < tone.size(); at += 960) {
    meter.Feed(tone.data() + at, 960, 1000 + static_cast<int64_t>(at / 48));
  }
  ASSERT_EQ(meter.Read(1300).tone_hz, 680);
  // 700 ms with nothing fed, then the first 20 ms slot: no window has ended, and the old reading is gone.
  const int64_t resumed = 1300 + HearingMeter::kHoldMs + 100;
  meter.Feed(tone.data(), 960, resumed);
  EXPECT_EQ(meter.Read(resumed).tone_hz, 0);
  EXPECT_EQ(meter.Read(resumed).since_ms, 1280 + HearingMeter::kHoldMs) << "not heard since the hold ran out";
  // A full window of the tone after the gap: heard again.
  for (int slot = 1; slot <= 5; ++slot) {
    meter.Feed(tone.data() + (960 * slot), 960, resumed + (20 * slot));
  }
  EXPECT_EQ(meter.Read(resumed + 100).tone_hz, 680);
}

// Through the engines: Opus, the jitter buffer, the mix and the denoiser on the way.
TEST(HearingCheckTest, TwoParticipantsHearEachOther) {
  AudioCallRig rig(2);
  ASSERT_EQ(rig.StartAll(), "");
  EXPECT_TRUE(rig.WaitAllHearEachOther(3s));
}

TEST(HearingCheckTest, AThreeWayCallHearsEveryoneByTone) {
  AudioCallRig rig(3);
  ASSERT_EQ(rig.StartAll(), "");
  EXPECT_TRUE(rig.WaitAllHearEachOther(3s));
}

TEST(HearingCheckTest, AMicGivingSilenceIsNotHeardThoughPacketsFlow) {
  AudioCallRig rig(2);
  ASSERT_EQ(rig.StartAll(), "");
  ASSERT_TRUE(rig.WaitAllHearEachOther(3s));

  const uint64_t silence = rig.At(0).script.Inject(Fault{FaultDevice::Mic, FaultOp::Read, FaultAction::Silence});
  EXPECT_TRUE(rig.WaitHears(1, 0, 3s, /*heard=*/false)) << "a silent mic is still heard";
  EXPECT_TRUE(rig.Hears(0, 1)) << "the other direction is untouched";
  const uint64_t rx_before = rig.At(1).engine->HealthSnapshot().rx_audio_frames;
  std::this_thread::sleep_for(300ms);
  EXPECT_GT(rig.At(1).engine->HealthSnapshot().rx_audio_frames, rx_before) << "packets still flow";

  rig.At(0).script.Remove(silence);
  EXPECT_TRUE(rig.WaitHears(1, 0, 3s)) << "the mic came back and is not heard";
}

TEST(HearingCheckTest, TheVoicePairPathIsHeardToo) {
  AudioCallRig rig(2, media_testing::FaultBackendOptions{true});
  ASSERT_EQ(rig.StartAll(), "");
  EXPECT_TRUE(rig.WaitAllHearEachOther(3s));
}

TEST(HearingCheckTest, OffByDefaultReportsNothing) {
  media_testing::FaultScript script;
  MediaDeviceArbiter devices(std::make_unique<media_testing::FaultDeviceBackend>(script));
  MediaEngine engine(devices);
  ASSERT_TRUE(engine.StartDuplex("call:off", [](const MediaPacket&) {}));
  for (const MediaStreamHealth& s : engine.HealthSnapshot().streams) {
    EXPECT_EQ(s.heard_since_ms, 0);
  }
  engine.Stop();
  (void)engine.WaitForRetiredSessions(5s);
}

} // namespace
} // namespace pp::media
