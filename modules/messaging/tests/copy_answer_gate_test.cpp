// A copy of a message sent to a device that asks for it: how often the same one, and how much to one account in a day.
#include "messaging/CardShowGate.h"
#include "messaging/CopyAnswerGate.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kStart = 5'000'000;

std::string Message(const size_t n) {
  return "m" + std::to_string(n);
}

TEST(CopyAnswerGateTest, TheSameMessageToTheSameDeviceOnceInTheGap) {
  CopyAnswerGate gate;
  EXPECT_TRUE(gate.Allow("bob", "phone", "m1", kStart));
  EXPECT_FALSE(gate.Allow("bob", "phone", "m1", kStart + 1));
  EXPECT_TRUE(gate.Allow("bob", "tablet", "m1", kStart + 1));
  EXPECT_TRUE(gate.Allow("bob", "phone", "m2", kStart + 1));
  EXPECT_TRUE(gate.Allow("cy", "phone", "m1", kStart + 1));
  EXPECT_FALSE(gate.Allow("bob", "phone", "m1", kStart + kCopyAnswerGapMs - 1)) << "a refused ask puts nothing off";
  EXPECT_TRUE(gate.Allow("bob", "phone", "m1", kStart + kCopyAnswerGapMs)) << "the answer may have been lost";
}

TEST(CopyAnswerGateTest, AnAccountHasADaysPartOfItsOwn) {
  CopyAnswerGate gate;
  for (size_t n = 0; n < kCopyAnswersPerDay; ++n) {
    ASSERT_TRUE(gate.Allow("bob", "phone-" + std::to_string(n % 7), Message(n), kStart + static_cast<int64_t>(n)));
  }
  EXPECT_FALSE(gate.Allow("bob", "phone", "more", kStart + 300));
  EXPECT_TRUE(gate.Allow("cy", "phone", "m1", kStart + 300)) << "another's is not touched";
  EXPECT_FALSE(gate.Allow("bob", "phone", "more", kStart + kCopyAnswerDayMs - 1));
  EXPECT_TRUE(gate.Allow("bob", "phone", "more", kStart + kCopyAnswerDayMs));
  for (size_t n = 1; n < kCopyAnswersPerDay; ++n) {
    ASSERT_TRUE(gate.Allow("bob", "phone", "next-" + std::to_string(n), kStart + kCopyAnswerDayMs));
  }
  EXPECT_FALSE(gate.Allow("bob", "phone", "again more", kStart + kCopyAnswerDayMs)) << "the next day is no larger";
}

TEST(CopyAnswerGateTest, LargeCopiesEndTheDaysPartSooner) {
  CopyAnswerGate gate;
  size_t sent = 0;
  while (gate.Allow("bob", "phone", Message(sent), kStart)) {
    gate.Took("bob", 100'000);
    ++sent;
  }
  EXPECT_EQ(sent, (kCopyAnswerBytesPerDay / 100'000) + 1) << "over by less than one";
  gate.Took("cy", kCopyAnswerBytesPerDay);
  EXPECT_TRUE(gate.Allow("cy", "phone", "m1", kStart)) << "nothing is counted for one that was sent nothing";
}

TEST(CopyAnswerGateTest, OneAnEarlierRunSentIsNotOfTheDaysPartAndIsAskedForInVain) {
  CopyAnswerGate gate;
  for (size_t n = 0; n < 2 * kCopyAnswersPerDay; ++n) {
    ASSERT_TRUE(gate.Allow("bob", "phone", Message(n), kStart));
    gate.SentBefore("bob");
  }
  EXPECT_FALSE(gate.Allow("bob", "phone", Message(0), kStart + 1));
  for (size_t n = 0; n < kCopyAnswersPerDay; ++n) {
    ASSERT_TRUE(gate.Allow("bob", "phone", "new-" + std::to_string(n), kStart + 1));
  }
  EXPECT_FALSE(gate.Allow("bob", "phone", "more", kStart + 1));
  gate.SentBefore("cy"); // nothing of it here
}

TEST(CopyAnswerGateTest, NothingIsKeptOfAnAccountOnceItsDayIsOver) {
  CopyAnswerGate gate;
  for (size_t n = 0; n < 100; ++n) {
    EXPECT_TRUE(gate.Allow("account-" + std::to_string(n), "phone", "m1", kStart));
  }
  EXPECT_EQ(gate.Accounts(), 100u);
  EXPECT_TRUE(gate.Allow("bob", "phone", "m1", kStart + kCopyAnswerDayMs));
  EXPECT_EQ(gate.Accounts(), 1u);
}

TEST(CopyAnswerGateTest, AMarkIsOneForAMessageAndADeviceAndNoMessagesId) {
  EXPECT_NE(CopySentMark("m1", "phone"), CopySentMark("m1", "tablet"));
  EXPECT_NE(CopySentMark("m1", "phone"), CopySentMark("m2", "phone"));
  EXPECT_NE(CopySentMark("m1", "phone").find('/'), std::string::npos) << "which a received message's id may not hold";
  EXPECT_NE(CopySentMark("1", "1"), CardShownMark(1, 0));
}

} // namespace
} // namespace pp::messaging
