// Our card sent on another account's word: how often to one, how often to all we have no tie with, and what is kept.
#include "messaging/CardShowGate.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

constexpr int64_t kStart = 5'000'000;
constexpr int64_t kCard = 1'800'000'000'000;

TEST(CardShowGateTest, OnceForAnAccountInTheGapAndAtOnceWithANewerCard) {
  for (const bool tied : {true, false}) {
    CardShowGate gate;
    EXPECT_FALSE(gate.ShownTo("bob", kCard, kStart));
    EXPECT_TRUE(gate.Allow("bob", tied, kCard, kStart));
    EXPECT_TRUE(gate.ShownTo("bob", kCard, kStart + kCardShowGapMs - 1));
    EXPECT_FALSE(gate.ShownTo("bob", kCard, kStart + kCardShowGapMs));
    EXPECT_FALSE(gate.ShownTo("bob", kCard + 1, kStart));
    EXPECT_FALSE(gate.Allow("bob", tied, kCard, kStart));
    EXPECT_FALSE(gate.Allow("bob", tied, kCard, kStart + kCardShowGapMs - 1));
    EXPECT_TRUE(gate.Allow("bob", tied, kCard + 1, kStart + kCardShowGapMs - 1)) << "a newer one";
    EXPECT_FALSE(gate.Allow("bob", tied, kCard, kStart + kCardShowGapMs)) << "the gap counts from the last";
    EXPECT_TRUE(gate.Allow("bob", tied, kCard + 1, kStart + (2 * kCardShowGapMs)));
  }
}

TEST(CardShowGateTest, ThoseWeHaveNoTieWithShareAWindowTheOthersNeitherTakeNorWaitFor) {
  CardShowGate gate;
  for (size_t n = 0; n < kUntiedCardShowsPerWindow; ++n) {
    EXPECT_TRUE(gate.Allow("member-" + std::to_string(n), true, kCard, kStart));
  }
  for (size_t n = 0; n < kUntiedCardShowsPerWindow; ++n) {
    EXPECT_TRUE(gate.Allow("other-" + std::to_string(n), false, kCard, kStart + static_cast<int64_t>(n)));
  }
  EXPECT_FALSE(gate.Allow("other-next", false, kCard, kStart + kCardShowWindowMs - 1));
  for (int n = 0; n < 500; ++n) {
    EXPECT_TRUE(gate.Allow("contact-" + std::to_string(n), true, kCard, kStart + 10)) << "whatever the others take";
  }
  EXPECT_TRUE(gate.Allow("other-next", false, kCard, kStart + kCardShowWindowMs)) << "refused is not counted";
  EXPECT_FALSE(gate.Allow("other-more", false, kCard, kStart + kCardShowWindowMs));
}

// Ever new accounts for an hour: the list stays small by itself, and nobody gets a second card in the gap.
TEST(CardShowGateTest, TheListBoundsItselfAndNothingLeavesItEarly) {
  CardShowGate gate;
  std::map<std::string, int64_t> last;
  size_t most = 0;
  int next = 0;
  for (int64_t at = kStart; at < kStart + (60 * kCardShowWindowMs); at += 250) {
    // One that asks again and again, and one never seen before.
    for (const std::string& account : {"again-" + std::to_string(next % 5), "new-" + std::to_string(next)}) {
      if (gate.Allow(account, false, kCard, at)) {
        if (const auto before = last.find(account); before != last.end()) {
          ASSERT_GE(at - before->second, kCardShowGapMs) << account;
        }
        last[account] = at;
      }
    }
    ++next;
    most = std::max(most, gate.Size());
  }
  const size_t windows = kCardShowGapMs / kCardShowWindowMs;
  EXPECT_LE(most, (windows + 1) * kUntiedCardShowsPerWindow);
  EXPECT_LE(last.size(), 61 * kUntiedCardShowsPerWindow);
  EXPECT_FALSE(gate.Allow("one", true, kCard, 0) && gate.Allow("one", true, kCard, 1));
}

TEST(CardShowGateTest, AMarkIsOneForACardAndTenMinutesAndNoMessagesId) {
  const int64_t now = kCard + 5;
  const std::string mark = CardShownMark(kCard, now);
  EXPECT_EQ(mark, CardShownMark(kCard, now + 1));
  EXPECT_NE(mark, CardShownMark(kCard + 1, now)) << "a newer card";
  EXPECT_NE(mark, CardShownMark(kCard, now + kCardShowGapMs));
  EXPECT_NE(mark, CardShownMark(kCard, now - kCardShowGapMs));
  EXPECT_NE(mark.find('/'), std::string::npos) << "which a received message's id may not hold";
}

} // namespace
} // namespace pp::messaging
