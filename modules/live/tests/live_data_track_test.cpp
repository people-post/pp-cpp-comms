#include "live/LiveDataTrack.h"

#include <gtest/gtest.h>

#include <vector>

namespace pp::live {
namespace {

std::vector<uint8_t> Frame(const uint8_t tag) {
  return std::vector<uint8_t>(8, tag);
}

TEST(LiveDataTrackTest, ThePayloadCarriesTheLifetimeAheadOfTheMessage) {
  const std::vector<uint8_t> message{'h', 'i'};
  const auto plain = EncodeLiveDataPayload(1500, message);
  EXPECT_EQ(plain, (std::vector<uint8_t>{0x05, 0xDC, 'h', 'i'}));
  const auto back = DecodeLiveDataPayload(plain);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->lifetime_ms, 1500);
  EXPECT_EQ(back->message, message);
  EXPECT_FALSE(DecodeLiveDataPayload(std::vector<uint8_t>{0x00}).has_value()) << "too short";
  EXPECT_FALSE(DecodeLiveDataPayload(std::vector<uint8_t>{0x00, 0x00, 'x'}).has_value()) << "a lifetime of 0";
  EXPECT_FALSE(DecodeLiveDataPayload(EncodeLiveDataPayload(60001, message)).has_value()) << "over a minute";
  EXPECT_FALSE(
      DecodeLiveDataPayload(EncodeLiveDataPayload(100, std::vector<uint8_t>(kLiveDataMaxMessageBytes + 1))).has_value())
      << "a message over 4 KiB";
}

TEST(LiveDataTrackTest, TheSenderNumbersEachChannelFromOne) {
  LiveDataSender sender;
  EXPECT_EQ(sender.NextSeq(0), 1u);
  EXPECT_EQ(sender.NextSeq(0), 2u);
  EXPECT_EQ(sender.NextSeq(3), 1u);
}

// Kept for their lifetime, sent again when asked; past it, gone.
TEST(LiveDataTrackTest, TheSenderResendsWhatItKeepsWithinItsLifetime) {
  LiveDataSender sender;
  sender.Keep(0, 1, 500, Frame(1), 1000);
  sender.Keep(0, 2, 500, Frame(2), 1010);
  sender.Keep(1, 1, 5000, Frame(9), 1020);
  EXPECT_EQ(sender.Resend(0, {2, 3}, 1100), std::vector<std::vector<uint8_t>>{Frame(2)}) << "3 was never sent";
  EXPECT_TRUE(sender.Resend(0, {1, 2}, 1600).empty()) << "both past their lifetime";
  EXPECT_EQ(sender.Resend(1, {1}, 1600), std::vector<std::vector<uint8_t>>{Frame(9)}) << "channel 1's lives longer";
}

TEST(LiveDataTrackTest, TheSenderKeepsWithinItsBudgetOldestFirst) {
  LiveDataTiming timing;
  timing.send_budget_bytes = 20;
  LiveDataSender sender(timing);
  sender.Keep(0, 1, 5000, Frame(1), 0);
  sender.Keep(0, 2, 5000, Frame(2), 0);
  sender.Keep(0, 3, 5000, Frame(3), 0); // 24 B: the oldest goes
  EXPECT_EQ(sender.KeptBytes(), 16u);
  EXPECT_TRUE(sender.Resend(0, {1}, 1).empty());
  EXPECT_EQ(sender.Resend(0, {3}, 1).size(), 1u);
}

// A lost last message shows no gap: it goes once more when nothing followed it.
TEST(LiveDataTrackTest, TheLastFrameGoesOnceMoreWhenNothingFollows) {
  LiveDataSender sender;
  sender.Keep(2, 1, 5000, Frame(1), 1000);
  sender.Keep(2, 2, 5000, Frame(2), 1050);
  ASSERT_EQ(sender.NextDueMs(), std::optional<int64_t>(1150));
  EXPECT_TRUE(sender.TailResends(1100).empty()) << "not yet";
  EXPECT_EQ(sender.TailResends(1150), std::vector<std::vector<uint8_t>>{Frame(2)});
  EXPECT_TRUE(sender.TailResends(2000).empty()) << "once";
  EXPECT_FALSE(sender.NextDueMs().has_value());
}

TEST(LiveDataTrackTest, TheReceiverHandsOverEachNewMessageOnceAsItComes) {
  LiveDataReceiver rx;
  EXPECT_TRUE(rx.OnFrame(7, 0, 11, 5, 1000, 0)) << "the first frame starts the count (nothing before it asked for)";
  EXPECT_TRUE(rx.OnFrame(7, 0, 11, 7, 1000, 1)) << "7 comes before 6: handed over, not held";
  EXPECT_EQ(rx.Missing(), 1u);
  EXPECT_TRUE(rx.OnFrame(7, 0, 11, 6, 1000, 2)) << "6, late";
  EXPECT_FALSE(rx.OnFrame(7, 0, 11, 6, 1000, 3)) << "6 again: a duplicate";
  EXPECT_FALSE(rx.OnFrame(7, 0, 11, 7, 1000, 3));
  EXPECT_EQ(rx.Missing(), 0u);
  EXPECT_TRUE(rx.OnFrame(7, 0, 12, 1, 1000, 4)) << "another instance: the sender restarted";
}

// A gap is asked for after the reorder wait, again while missing, and given up once its lifetime passed.
TEST(LiveDataTrackTest, AGapIsAskedForThenGivenUpAtItsLifetime) {
  LiveDataTiming timing;
  timing.reorder_wait_ms = 20;
  timing.reask_ms = 100;
  LiveDataReceiver rx(timing);
  ASSERT_TRUE(rx.OnFrame(3, 1, 1, 1, 300, 0));
  ASSERT_TRUE(rx.OnFrame(3, 1, 1, 4, 300, 10)); // 2 and 3 missing, noticed at 10
  EXPECT_TRUE(rx.Tick(20).ask.empty()) << "within the reorder wait";
  auto step = rx.Tick(30);
  ASSERT_EQ(step.ask.size(), 1u);
  EXPECT_EQ(step.ask[0].stream_id, 3u);
  EXPECT_EQ(step.ask[0].channel, 1);
  EXPECT_EQ(step.ask[0].seqs, (std::vector<uint32_t>{2, 3}));
  EXPECT_TRUE(rx.Tick(100).ask.empty()) << "asked lately";
  ASSERT_TRUE(rx.OnFrame(3, 1, 1, 2, 300, 120)); // the repair of 2 came
  step = rx.Tick(130);
  ASSERT_EQ(step.ask.size(), 1u);
  EXPECT_EQ(step.ask[0].seqs, std::vector<uint32_t>{3}) << "only 3 is asked again";
  step = rx.Tick(310);
  ASSERT_EQ(step.lost.size(), 1u);
  EXPECT_EQ(step.lost[0].seq, 3u) << "given up: its lifetime passed since it was noticed";
  EXPECT_FALSE(rx.OnFrame(3, 1, 1, 3, 300, 320)) << "a message given up is not handed over late";
  EXPECT_FALSE(rx.NextDueMs().has_value());
}

TEST(LiveDataTrackTest, TooManyGapsGiveTheOldestUpAtOnceAndAsksAreBounded) {
  LiveDataReceiver rx;
  ASSERT_TRUE(rx.OnFrame(1, 0, 1, 1, 1000, 0));
  ASSERT_TRUE(rx.OnFrame(1, 0, 1, 1 + LiveDataReceiver::kMaxGapsPerChannel + 11, 1000, 0)); // 266 missing
  EXPECT_EQ(rx.Missing(), LiveDataReceiver::kMaxGapsPerChannel);
  const auto step = rx.Tick(100);
  EXPECT_EQ(step.lost.size(), 10u) << "the oldest past the bound";
  size_t asked = 0;
  for (const auto& ask : step.ask) {
    EXPECT_LE(ask.seqs.size(), 64u);
    asked += ask.seqs.size();
  }
  EXPECT_EQ(asked, LiveDataReceiver::kMaxGapsPerChannel);
}

TEST(LiveDataTrackTest, ASenderThatLeftIsForgotten) {
  LiveDataReceiver rx;
  ASSERT_TRUE(rx.OnFrame(9, 0, 1, 1, 1000, 0));
  ASSERT_TRUE(rx.OnFrame(9, 0, 1, 3, 1000, 0));
  rx.Forget(9);
  EXPECT_EQ(rx.Missing(), 0u);
  EXPECT_TRUE(rx.Tick(5000).lost.empty());
}

TEST(LiveDataTrackTest, FromTheFirstEverythingBeforeTheFirstFrameIsAskedFor) {
  LiveDataTiming timing;
  timing.reorder_wait_ms = 20;
  LiveDataReceiver rx(timing);
  rx.FromFirst(4, 15);
  ASSERT_TRUE(rx.OnFrame(4, 15, 1, 3, 1000, 0)) << "handed over as it comes";
  EXPECT_EQ(rx.Missing(), 2u);
  const auto step = rx.Tick(30);
  ASSERT_EQ(step.ask.size(), 1u);
  EXPECT_EQ(step.ask[0].seqs, (std::vector<uint32_t>{1, 2})) << "the sender's count starts at 1";
  ASSERT_TRUE(rx.OnFrame(4, 15, 1, 1, 1000, 40));
  ASSERT_TRUE(rx.OnFrame(4, 15, 1, 2, 1000, 40));
  EXPECT_EQ(rx.Missing(), 0u);
  // Without it, a first frame starts the count.
  ASSERT_TRUE(rx.OnFrame(5, 15, 1, 3, 1000, 0));
  EXPECT_EQ(rx.Missing(), 0u);
}

TEST(LiveDataTrackTest, FromTheFirstASenderHeardLateHasOnlyItsLastFramesAskedFor) {
  LiveDataReceiver rx;
  rx.FromFirst(4, 15);
  ASSERT_TRUE(rx.OnFrame(4, 15, 1, 1'000'000, 1000, 0));
  EXPECT_EQ(rx.Missing(), LiveDataReceiver::kMaxGapsPerChannel);
  EXPECT_TRUE(rx.Tick(100).lost.empty()) << "what came before the bound is its history, not a loss";
  // Asked for once a frame came: one that comes after is no longer from the first.
  rx.FromFirst(4, 15);
  ASSERT_TRUE(rx.OnFrame(4, 15, 1, 1'000'001, 1000, 0));
  EXPECT_EQ(rx.Missing(), LiveDataReceiver::kMaxGapsPerChannel);
}

} // namespace
} // namespace pp::live
