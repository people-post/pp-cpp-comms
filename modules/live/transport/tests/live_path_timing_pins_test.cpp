// The timings of a pair's paths (the mesh's live paths, mesh/live/LivePathLogic.h) that live-sessions S2's traces depend
// on (LS004, DESIGN § Risks and pins: "a timing moves"), pinned with the decision each comes from: a change is a
// decision first, then here. Calls' own are in calls (live_timing_pins_test.cpp).
#include "live/LiveBundleLogic.h"
#include "mesh/live/LivePathLogic.h"

#include <gtest/gtest.h>

#include "live/types/Names.h"

namespace pp::live {
namespace {

TEST(LivePathTimingPinsTest, TheConstantsTheTracesDependOn) {
  // K008: the active path heartbeats every 500 ms, a standby every 10 s (hot); the active path silent 1.5 s fails over
  // (≈ 3 missed heartbeats); a session with no path waits 30 s for one, the paths and live alike.
  EXPECT_EQ(mesh::kLivePathActiveHeartbeatMs, 500);
  EXPECT_EQ(mesh::kLivePathStandbyHeartbeatMs, 10'000);
  EXPECT_EQ(mesh::kLivePathActiveSilenceFailoverMs, 1'500);
  EXPECT_EQ(kLiveReconnectWindowMs, 30'000);
  EXPECT_EQ(mesh::kLivePathReconnectWindowMs, kLiveReconnectWindowMs);
  // k4 / k7 around K008: silent 3 s with no standby is lost; a standby silent 25 s is stale; no second failover for
  // 3 s; a quiet rebind has 1 s before the loss is said.
  EXPECT_EQ(mesh::kLivePathActiveSilenceLostMs, 3'000);
  EXPECT_EQ(mesh::kLivePathStandbyStaleMs, 25'000);
  EXPECT_EQ(mesh::kLivePathFailoverHoldDownMs, 3'000);
  EXPECT_EQ(mesh::kLivePathQuietRebindGraceMs, 1'000);
}

// The values above are the ones the logic reads: stepped at the pinned times, it turns exactly there.
TEST(LivePathTimingPinsTest, TheLogicTurnsAtThePinnedTimes) {
  // K008: silent 1.5 s with a standby fails over; 3 s without one is lost.
  mesh::LiveFailoverInput in;
  in.peer_heartbeats = true;
  in.have_standby = true;
  in.standby_link_alive = true;
  in.active_silence_ms = 1'499;
  EXPECT_FALSE(mesh::ShouldFailOverToStandby(in));
  in.active_silence_ms = 1'500;
  EXPECT_TRUE(mesh::ShouldFailOverToStandby(in));
  in.since_failover_ms = 2'999;
  EXPECT_FALSE(mesh::ShouldFailOverToStandby(in)) << "held down";
  in.since_failover_ms = 3'000;
  EXPECT_TRUE(mesh::ShouldFailOverToStandby(in));
  in.have_standby = false;
  in.active_silence_ms = 2'999;
  EXPECT_FALSE(mesh::ShouldEnterPathLost(in));
  in.active_silence_ms = 3'000;
  EXPECT_TRUE(mesh::ShouldEnterPathLost(in));
}

} // namespace
} // namespace pp::live
