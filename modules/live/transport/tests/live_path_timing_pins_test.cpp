// The timings of a pair's paths (the live paths, live/transport/LivePathLogic.h) that live-sessions S2's traces depend
// on (LS004, DESIGN § Risks and pins: "a timing moves"), pinned with the decision each comes from: a change is a
// decision first, then here. Calls' own are in calls (live_timing_pins_test.cpp).
#include "live/LiveBundleLogic.h"
#include "live/transport/LivePathLogic.h"
#include "mesh/host/AmpLinkConfig.h"

#include <gtest/gtest.h>

#include <chrono>

#include "live/types/Names.h"

namespace pp::live {
namespace {

TEST(LivePathTimingPinsTest, TheConstantsTheTracesDependOn) {
  // K008: the active path heartbeats every 500 ms, a standby every 10 s (hot); the active path silent 1.5 s fails over
  // (≈ 3 missed heartbeats); a session with no path waits 30 s for one, the paths and live alike.
  EXPECT_EQ(kLivePathActiveHeartbeatMs, 500);
  EXPECT_EQ(kLivePathStandbyHeartbeatMs, 10'000);
  EXPECT_EQ(kLivePathActiveSilenceFailoverMs, 1'500);
  EXPECT_EQ(kLiveReconnectWindowMs, 30'000);
  EXPECT_EQ(kLivePathReconnectWindowMs, kLiveReconnectWindowMs);
  // k4 / k7 around K008: silent 3 s with no standby is lost; a standby silent 25 s is stale; no second failover for
  // 3 s; a quiet rebind has 1 s before the loss is said.
  EXPECT_EQ(kLivePathActiveSilenceLostMs, 3'000);
  EXPECT_EQ(kLivePathStandbyStaleMs, 25'000);
  EXPECT_EQ(kLivePathFailoverHoldDownMs, 3'000);
  EXPECT_EQ(kLivePathQuietRebindGraceMs, 1'000);
}

// What the paths run on is the mesh host's limits, not the constants above: each role's preset gives the same values. A
// change there is a decision here too (the redial's hold, the traces and calls' own windows are built on them).
TEST(LivePathTimingPinsTest, TheHostsPresetsGiveTheseTimes) {
  using std::chrono::milliseconds;
  for (const mesh::MeshRole role : {mesh::MeshRole::Phone, mesh::MeshRole::Desktop, mesh::MeshRole::ServingNode}) {
    const mesh::MeshLimits limits = mesh::PresetFor(role);
    EXPECT_EQ(limits.active_heartbeat, milliseconds(kLivePathActiveHeartbeatMs));
    EXPECT_EQ(limits.standby_heartbeat, milliseconds(kLivePathStandbyHeartbeatMs));
    EXPECT_EQ(limits.active_silence_failover, milliseconds(kLivePathActiveSilenceFailoverMs));
    EXPECT_EQ(limits.active_silence_lost, milliseconds(kLivePathActiveSilenceLostMs));
    EXPECT_EQ(limits.reconnect_window, milliseconds(kLivePathReconnectWindowMs));
    EXPECT_EQ(limits.migrate_timeout, milliseconds(kLivePathMigrateTimeoutMs));
  }
}

// The values above are the ones the logic reads: stepped at the pinned times, it turns exactly there.
TEST(LivePathTimingPinsTest, TheLogicTurnsAtThePinnedTimes) {
  // K008: silent 1.5 s with a standby fails over; 3 s without one is lost.
  LiveFailoverInput in;
  in.peer_heartbeats = true;
  in.have_standby = true;
  in.standby_link_alive = true;
  in.active_silence_ms = 1'499;
  EXPECT_FALSE(ShouldFailOverToStandby(in));
  in.active_silence_ms = 1'500;
  EXPECT_TRUE(ShouldFailOverToStandby(in));
  in.since_failover_ms = 2'999;
  EXPECT_FALSE(ShouldFailOverToStandby(in)) << "held down";
  in.since_failover_ms = 3'000;
  EXPECT_TRUE(ShouldFailOverToStandby(in));
  in.have_standby = false;
  in.active_silence_ms = 2'999;
  EXPECT_FALSE(ShouldEnterPathLost(in));
  in.active_silence_ms = 3'000;
  EXPECT_TRUE(ShouldEnterPathLost(in));
}

} // namespace
} // namespace pp::live
