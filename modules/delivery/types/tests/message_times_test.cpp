// A message's two times (ThreadMessage::timestamp, its writer's, and received_at, ours): what places it, and what it
// shows (pp-specs programs/outside-time, § 5).
#include "delivery/types/MessageRecordTypes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

constexpr int64_t kLeast = std::numeric_limits<int64_t>::min();
constexpr int64_t kMost = std::numeric_limits<int64_t>::max();
constexpr int64_t kNow = 1000;

ThreadMessage Of(const int64_t sent, const int64_t got) {
  ThreadMessage message;
  message.timestamp = sent;
  message.received_at = got;
  return message;
}

TEST(MessageTimesTest, AMessageGotHereGoesByThatAndShowsNoLaterTime) {
  for (const int64_t sent : {kLeast, int64_t{0}, int64_t{899}, int64_t{900}, int64_t{901}, kMost}) {
    EXPECT_EQ(MessageGotMs(Of(sent, 900), kNow), 900) << sent;
    EXPECT_EQ(MessageShownMs(Of(sent, 900), kNow), sent < 900 ? sent : 900) << sent;
  }
}

TEST(MessageTimesTest, ARowWithoutATimeOfReceiptGoesByItsOwnHeldToNow) {
  for (const int64_t sent : {kLeast, int64_t{0}, kNow - 1, kNow, kNow + 1, kMost}) {
    EXPECT_EQ(MessageGotMs(Of(sent, 0), kNow), sent < kNow ? sent : kNow) << sent;
    EXPECT_EQ(MessageShownMs(Of(sent, 0), kNow), sent < kNow ? sent : kNow) << sent;
  }
}

// Our clock was set back since: what came keeps the time it came at.
TEST(MessageTimesTest, ATimeOfReceiptIsNotHeldToNow) {
  EXPECT_EQ(MessageGotMs(Of(1500, 2000), kNow), 2000);
  EXPECT_EQ(MessageShownMs(Of(1500, 2000), kNow), 1500);
}

} // namespace
} // namespace pp::delivery
