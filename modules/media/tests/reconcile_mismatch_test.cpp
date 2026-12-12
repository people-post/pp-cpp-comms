#include "media/ReconcileMismatch.h"

#include <gtest/gtest.h>

#include "media/types/Names.h"

namespace pp::media {
namespace {

using M = ReconcileMismatch;

TEST(ReconcileMismatchTest, RepairsAtOnceThenBacksOff) {
  M m("session", "mode in_communication");
  EXPECT_FALSE(m.Active());
  EXPECT_TRUE(m.Seen(0, "mode normal", "set the call's mode"));
  EXPECT_TRUE(m.Active());
  EXPECT_EQ(m.SinceMs(), 0);
  EXPECT_FALSE(m.Seen(999, "mode normal", "set"));
  EXPECT_TRUE(m.Seen(1000, "mode normal", "set")); // 1 s after the first
  EXPECT_FALSE(m.Seen(2999, "mode normal", "set"));
  EXPECT_TRUE(m.Seen(3000, "mode normal", "set")); // then 2 s
  EXPECT_FALSE(m.Seen(6999, "mode normal", "set"));
  EXPECT_TRUE(m.Seen(7000, "mode normal", "set")); // then 4 s
  EXPECT_EQ(m.Attempts(), 4);
}

TEST(ReconcileMismatchTest, TheBackoffStopsAtItsCap) {
  M m("focus", "held");
  int64_t now = 0;
  int64_t last = 0;
  for (int i = 0; i < 200; ++i, now += 500) {
    if (m.Seen(now, "lost", "ask")) {
      if (m.Attempts() > 1) {
        EXPECT_LE(now - last, M::kMaxBackoffMs);
      }
      last = now;
    }
  }
  EXPECT_GE(m.Attempts(), 6);
}

TEST(ReconcileMismatchTest, IsToldAfterThreeRepairsOrTenSeconds) {
  M m("focus", "held");
  ASSERT_TRUE(m.Seen(0, "lost", "ask"));
  EXPECT_FALSE(m.Reported(0));
  ASSERT_TRUE(m.Seen(1000, "lost", "ask"));
  EXPECT_FALSE(m.Reported(1000));
  ASSERT_TRUE(m.Seen(3000, "lost", "ask"));
  EXPECT_TRUE(m.Reported(3000)) << "three repairs and still there";

  M slow("session", "ours");
  ASSERT_TRUE(slow.Seen(0, "x", "a"));
  EXPECT_FALSE(slow.Reported(9999));
  EXPECT_TRUE(slow.Reported(10000)) << "ten seconds and still there";
}

TEST(ReconcileMismatchTest, GoneEndsItAndTheNextOneStartsClean) {
  M m("session", "ours");
  ASSERT_TRUE(m.Seen(0, "x", "a"));
  ASSERT_TRUE(m.Seen(1000, "x", "a"));
  m.Gone(1500);
  EXPECT_FALSE(m.Active());
  EXPECT_FALSE(m.Reported(20000));
  EXPECT_TRUE(m.Seen(1600, "y", "a")) << "a new mismatch repairs at once";
  EXPECT_EQ(m.Attempts(), 1);
  EXPECT_EQ(m.Observed(), "y");
}

TEST(ReconcileMismatchTest, ANoticeRepairsAtOnce) {
  M m("focus", "held");
  ASSERT_TRUE(m.Seen(0, "lost", "ask"));
  ASSERT_TRUE(m.Seen(1000, "lost", "ask"));
  EXPECT_FALSE(m.Seen(1500, "lost", "ask"));
  m.ResetBackoff();
  EXPECT_TRUE(m.Seen(1500, "lost", "ask"));
}

TEST(ReconcileMismatchTest, EndAndGoneAreNoOpsWhenNothingIsOpen) {
  M m("route", "earpiece");
  m.Gone(0);
  m.End(0);
  EXPECT_FALSE(m.Active());
  ASSERT_TRUE(m.Seen(10, "speaker", "a"));
  m.End(20);
  EXPECT_FALSE(m.Active());
}

} // namespace
} // namespace pp::media
