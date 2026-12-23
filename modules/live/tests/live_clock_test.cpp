#include "live/types/LiveClock.h"
#include "live/testing/LiveManualClock.h"

#include <gtest/gtest.h>

namespace pp::live {
namespace {

TEST(LiveClock, TheProcessClocksOnlyMoveForward) {
  for (const LiveClock* clock : {&MonotonicNowLiveClock(), &SteadyLiveClock()}) {
    const int64_t first = clock->NowMs();
    EXPECT_GE(clock->NowMs(), first);
  }
  EXPECT_EQ(&MonotonicNowLiveClock(), &MonotonicNowLiveClock()) << "one per process";
}

TEST(LiveClock, AManualClockReadsWhatTheTestSets) {
  live_testing::LiveManualClock clock(1000);
  const LiveClock& read = clock;
  EXPECT_EQ(read.NowMs(), 1000);
  clock.Advance(250);
  EXPECT_EQ(read.NowMs(), 1250);
  clock.Set(42);
  EXPECT_EQ(read.NowMs(), 42);
}

} // namespace
} // namespace pp::live
