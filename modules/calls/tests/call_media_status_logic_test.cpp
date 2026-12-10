#include "calls/CallMediaStatusLogic.h"

#include <gtest/gtest.h>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

// V037: the session's path shows as the call's media Status; idle / stopped change nothing.
TEST(CallMediaStatusLogicTest, PlannerProgressMapsToStatus) {
  const auto relay = [](const LiveSessionPath::State state, const LiveSessionPath::Take take) {
    LiveSessionPath p;
    p.state = state;
    p.transport = LivePathKind::RelaySeat;
    p.take = take;
    return p;
  };
  using Take = LiveSessionPath::Take;
  using S = LiveSessionPath::State;
  EXPECT_EQ(MediaStatusForHopProgress(relay(S::Connecting, Take::Waiting)), CallMediaStatus::HopWaiting);
  EXPECT_EQ(MediaStatusForHopProgress(relay(S::Connecting, Take::Attach)), CallMediaStatus::HopAttaching);
  EXPECT_EQ(MediaStatusForHopProgress(relay(S::Connecting, Take::Move)), CallMediaStatus::Migrating);
  EXPECT_EQ(MediaStatusForHopProgress(relay(S::Live, Take::None)), CallMediaStatus::HopLive);
  EXPECT_EQ(MediaStatusForHopProgress(relay(S::Recovering, Take::None)), CallMediaStatus::HopAttaching);
  EXPECT_EQ(MediaStatusForHopProgress(relay(S::Idle, Take::None)), std::nullopt);
  EXPECT_EQ(MediaStatusForHopProgress(relay(S::Stopped, Take::None)), std::nullopt);
  LiveSessionPath pair_moving;
  pair_moving.state = S::Live;
  pair_moving.transport = LivePathKind::Pair;
  pair_moving.take = Take::Move;
  EXPECT_EQ(MediaStatusForHopProgress(pair_moving), CallMediaStatus::Migrating) << "a take beside the pair";
  pair_moving.take = Take::None;
  EXPECT_EQ(MediaStatusForHopProgress(pair_moving), std::nullopt) << "the pair's own: not the relay's to say";

  const auto path = [](const LiveSessionPath::State state, const LiveSessionPath::Why why) {
    LiveSessionPath p;
    p.state = state;
    p.why = why;
    return p;
  };
  using S = LiveSessionPath::State;
  using W = LiveSessionPath::Why;
  EXPECT_EQ(MediaStatusForDirectProgress(path(S::Connecting, W::None)), CallMediaStatus::DirectConnecting);
  EXPECT_EQ(MediaStatusForDirectProgress(path(S::Recovering, W::LinkLost)), CallMediaStatus::Reconnecting);
  EXPECT_EQ(MediaStatusForDirectProgress(path(S::Recovering, W::NeverHeard)), CallMediaStatus::Reconnecting)
      << "LS009 change 3: never heard reads as reconnecting";
  EXPECT_EQ(MediaStatusForDirectProgress(path(S::Live, W::None)), std::nullopt)
      << "DirectConnected moves the call to DirectLive";
  EXPECT_EQ(MediaStatusForDirectProgress(path(S::Idle, W::None)), std::nullopt);
}

// A SoftMigrate arms only from a 1:1 or undecided Status — never over a hop already in progress. A 1:1
// that is reconnecting is still a 1:1: a third join takes it to the hop (lab group_call_three).
TEST(CallMediaStatusLogicTest, SoftMigrateArmsFromDirectStatusesOnly) {
  for (const auto status : {CallMediaStatus::None, CallMediaStatus::Deciding, CallMediaStatus::DirectConnecting,
                            CallMediaStatus::DirectLive, CallMediaStatus::Reconnecting}) {
    EXPECT_TRUE(SoftMigrateMayArm(status)) << static_cast<int>(status);
  }
  for (const auto status : {CallMediaStatus::HopWaiting, CallMediaStatus::HopAttaching, CallMediaStatus::HopLive,
                            CallMediaStatus::Migrating}) {
    EXPECT_FALSE(SoftMigrateMayArm(status)) << static_cast<int>(status);
  }
}

TEST(CallMediaStatusLogicTest, DirectArmingRequestHonoredDuringSetUpOnly) {
  for (const auto phase : {CallPhase::Accepting, CallPhase::JoinedLocal, CallPhase::MediaConnecting}) {
    EXPECT_TRUE(ShouldHonorDirectArmingRequest(phase)) << static_cast<int>(phase);
  }
  for (const auto phase : {CallPhase::Idle, CallPhase::Ringing, CallPhase::OutboundCalling, CallPhase::InCall}) {
    EXPECT_FALSE(ShouldHonorDirectArmingRequest(phase)) << static_cast<int>(phase);
  }
}

} // namespace
} // namespace pp::calls
