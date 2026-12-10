#include "calls/CallMediaStatusLogic.h"

#include <gtest/gtest.h>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

// V037: a path planner's progress shows as the call's media Status; idle / stopping change nothing.
TEST(CallMediaStatusLogicTest, PlannerProgressMapsToStatus) {
  EXPECT_EQ(MediaStatusForHopProgress(LiveRelayPlannerPhase::WaitingAttach), CallMediaStatus::HopWaiting);
  EXPECT_EQ(MediaStatusForHopProgress(LiveRelayPlannerPhase::Attaching), CallMediaStatus::HopAttaching);
  EXPECT_EQ(MediaStatusForHopProgress(LiveRelayPlannerPhase::Live), CallMediaStatus::HopLive);
  EXPECT_EQ(MediaStatusForHopProgress(LiveRelayPlannerPhase::Migrating), CallMediaStatus::Migrating);
  EXPECT_EQ(MediaStatusForHopProgress(LiveRelayPlannerPhase::Idle), std::nullopt);
  EXPECT_EQ(MediaStatusForHopProgress(LiveRelayPlannerPhase::Stopping), std::nullopt);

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
  for (const auto status :
       {CallMediaStatus::None, CallMediaStatus::Deciding, CallMediaStatus::DirectConnecting,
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
