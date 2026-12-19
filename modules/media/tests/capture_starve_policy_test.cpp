#include "media/CaptureStarvePolicy.h"

#include <gtest/gtest.h>
#include "media/types/Names.h"

namespace pp::media {
namespace {

using P = CaptureStarvePolicy;

// An SDL mic is reopened as soon as it goes silent (wedged Android AudioRecord), at any age.
TEST(CaptureStarvePolicyTest, SdlDeviceReopensAfterHalfASecond) {
  EXPECT_EQ(P::ReopenAfterMs(false, 0), P::kSilenceAfterMs);
  EXPECT_EQ(P::ReopenAfterMs(false, 60'000), P::kSilenceAfterMs);
}

// Voice processing that has not warmed up is not "starved" at 500 ms — reopening it then restarted it in a loop for up
// to a minute.
TEST(CaptureStarvePolicyTest, VoiceProcessingGetsAWarmUpAfterEachOpen) {
  EXPECT_EQ(P::ReopenAfterMs(true, 0), P::kVoiceWarmupMs);
  EXPECT_EQ(P::ReopenAfterMs(true, 700), P::kVoiceWarmupMs) << "the 2026-09-29 loop reopened here";
  EXPECT_EQ(P::ReopenAfterMs(true, P::kVoiceWarmupMs - 1), P::kVoiceWarmupMs);
}

TEST(CaptureStarvePolicyTest, WarmVoiceProcessingStallsAfterOneSecond) {
  EXPECT_EQ(P::ReopenAfterMs(true, P::kVoiceWarmupMs), P::kVoiceStallMs);
  EXPECT_EQ(P::ReopenAfterMs(true, 60'000), P::kVoiceStallMs);
  EXPECT_GT(P::kVoiceStallMs, P::kSilenceAfterMs);
}

// PCM right after a reopen does not clear the run of starvation reopens (else the fallback to SDL
// never triggered); only a unit that kept running does.
TEST(CaptureStarvePolicyTest, OnlyAUnitThatKeptRunningEndsTheReopenRun) {
  EXPECT_FALSE(P::HealthyAfterOpen(0));
  EXPECT_FALSE(P::HealthyAfterOpen(P::kVoiceHealthyMs - 1));
  EXPECT_TRUE(P::HealthyAfterOpen(P::kVoiceHealthyMs));
}

// Exact zeros are a silent mic (G5). From voice processing only when the unit gave no signal since it opened (R4): it
// gates its output while the far end talks (AR012), and reopening it then chopped what the listener heard.
TEST(CaptureStarvePolicyTest, ExactZerosFromVoiceProcessingCountOnlyBeforeAnySignal) {
  EXPECT_FALSE(P::Silent(false, P::kSilentAfterMs - 1, true, 60'000));
  EXPECT_TRUE(P::Silent(false, P::kSilentAfterMs, true, 60'000)) << "a mic without voice processing: G5";
  EXPECT_FALSE(P::Silent(true, 60'000, true, 60'000)) << "a unit that gave signal gates, however long";
  EXPECT_TRUE(P::Silent(true, P::kSilentAfterMs, false, P::kVoiceWarmupMs)) << "R4: a unit dead from its open";
  EXPECT_FALSE(P::Silent(true, P::kSilentAfterMs, false, P::kVoiceWarmupMs - 1)) << "not before its warm-up";
}

// Whether a voice unit runs is its callbacks' cadence, not its input's content (G19): a unit that called back and then
// stopped for a few buffer periods does not run, whatever its warm-up; one that never called back is given a start's
// lag first; until then it is not known.
TEST(CaptureStarvePolicyTest, AUnitThatStoppedCallingBackDoesNotRunWhateverItsWarmUp) {
  EXPECT_EQ(P::VoiceUnitStopped(100, 10), false);
  EXPECT_EQ(P::VoiceUnitStopped(500, P::kVoiceCallbackGapMs), true) << "inside the warm-up (3 s) too";
  EXPECT_LT(P::kVoiceCallbackGapMs, P::kVoiceWarmupMs);
  EXPECT_EQ(P::VoiceUnitStopped(P::kVoiceFirstCallbackMs - 1, std::nullopt), std::nullopt) << "not known yet";
  EXPECT_EQ(P::VoiceUnitStopped(P::kVoiceFirstCallbackMs, std::nullopt), true);
}

} // namespace
} // namespace pp::media
