#include "calls/CallMediaStatusLogic.h"

#include <gtest/gtest.h>

#include <vector>
#include "live/testing/SessionPaths.h"
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

// LS009 5c (change 9): the Status is a projection of the call's pick and its session's path, as a table.
TEST(CallMediaStatusLogicTest, TheStatusIsAProjectionOfTheCallAndItsPath) {
  using S = LiveSessionPath::State;
  using W = LiveSessionPath::Why;
  using Take = LiveSessionPath::Take;
  using live_testing::PairPathAt;
  using live_testing::RelayPathAt;
  struct Row {
    CallMediaFacts facts;
    CallMediaStatus status;
    Take take;
  };
  const LiveSessionPath idle;
  LiveSessionPath pair_moving = PairPathAt(S::Live);
  pair_moving.take = Take::Move;
  const std::vector<Row> rows = {
      {{CallMediaPath::Undecided, idle}, CallMediaStatus::None, Take::None}, // a ring, or deciding its path
      {{CallMediaPath::Direct, idle}, CallMediaStatus::Connecting, Take::None},
      {{CallMediaPath::Direct, PairPathAt(S::Connecting)}, CallMediaStatus::Connecting, Take::None},
      {{CallMediaPath::Direct, PairPathAt(S::Live)}, CallMediaStatus::Live, Take::None},
      {{CallMediaPath::Direct, PairPathAt(S::Recovering, W::LinkLost)}, CallMediaStatus::Reconnecting, Take::None},
      {{CallMediaPath::Direct, PairPathAt(S::Recovering, W::NeverHeard)},
       CallMediaStatus::Reconnecting,
       Take::None},                                                             // LS009 change 3
      {{CallMediaPath::Hop, idle}, CallMediaStatus::Connecting, Take::Waiting}, // the relay's, no take yet
      {{CallMediaPath::Hop, RelayPathAt(S::Connecting, Take::Waiting)}, CallMediaStatus::Connecting, Take::Waiting},
      {{CallMediaPath::Hop, RelayPathAt(S::Connecting, Take::Attach)}, CallMediaStatus::Connecting, Take::Attach},
      {{CallMediaPath::Hop, pair_moving}, CallMediaStatus::Connecting, Take::Move}, // the 2 -> 3 move
      {{CallMediaPath::Hop, RelayPathAt(S::Live)}, CallMediaStatus::Live, Take::None},
      {{CallMediaPath::Hop, RelayPathAt(S::Recovering)}, CallMediaStatus::Reconnecting, Take::None},
      // k4: a call that was live never reads Connecting again unless it moves onto the relay.
      {{CallMediaPath::Direct, PairPathAt(S::Connecting), true}, CallMediaStatus::Reconnecting, Take::None},
      {{CallMediaPath::Direct, PairPathAt(S::Stopped), true}, CallMediaStatus::Reconnecting, Take::None},
      {{CallMediaPath::Hop, pair_moving, true}, CallMediaStatus::Connecting, Take::Move},
      {{CallMediaPath::Hop, idle, true}, CallMediaStatus::Connecting, Take::Waiting},
      {{CallMediaPath::Hop, RelayPathAt(S::Live), true}, CallMediaStatus::Live, Take::None},
  };
  for (const Row& row : rows) {
    EXPECT_EQ(CallMediaStatusOf(row.facts), row.status)
        << CallMediaPathName(row.facts.pick) << " " << LivePathStateName(row.facts.path.state);
    EXPECT_EQ(CallMediaTakeOf(row.facts), row.take)
        << CallMediaPathName(row.facts.pick) << " " << LivePathStateName(row.facts.path.state);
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
