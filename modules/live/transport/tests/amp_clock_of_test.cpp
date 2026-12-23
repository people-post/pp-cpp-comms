#include "live/transport/AmpClockOf.h"
#include "live/testing/LiveManualClock.h"

#include <gtest/gtest.h>

namespace pp::live {
namespace {

TEST(AmpClockOf, TheMeshReadsTheLiveClockItWasGiven) {
  live_testing::LiveManualClock clock(500);
  const AmpClockOf amp(clock);
  const pp::adp::Clock& read = amp;
  EXPECT_EQ(read.NowMs(), 500);
  clock.Advance(1500);
  EXPECT_EQ(read.NowMs(), 2000);
}

} // namespace
} // namespace pp::live
