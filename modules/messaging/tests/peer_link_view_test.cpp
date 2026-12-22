// A direct chat's view of its peer's link, made from the reach's PeerLink in records' words (records-off-network R4,
// the link view (a)): each phase's path, the retry, and where a relay carries the messages instead.

#include "messaging/PeerLinkViews.h"

#include <gtest/gtest.h>

namespace pp::messaging {
namespace {

PeerLink LinkIn(PeerLinkPhase phase, bool carried = false) {
  return PeerLink{.phase = phase, .device = "device-1", .carried = carried};
}

TEST(PeerLinkViewTest, ALinkUpIsDirectOrThroughAHop) {
  EXPECT_EQ(PeerLinkViewOf(LinkIn(PeerLinkPhase::Linked), false).path_kind, ThreadPeerPathKind::Direct);
  EXPECT_EQ(PeerLinkViewOf(LinkIn(PeerLinkPhase::Linked, true), false).path_kind, ThreadPeerPathKind::ViaHop);
}

TEST(PeerLinkViewTest, AWaitingLinkIsDegradedAndOffersARetry) {
  const ThreadPeerLinkView waiting = PeerLinkViewOf(LinkIn(PeerLinkPhase::Waiting), false);
  EXPECT_EQ(waiting.path_kind, ThreadPeerPathKind::Degraded);
  EXPECT_TRUE(waiting.show_retry);
  for (const PeerLinkPhase phase :
       {PeerLinkPhase::Unavailable, PeerLinkPhase::Idle, PeerLinkPhase::Reaching, PeerLinkPhase::Linked}) {
    EXPECT_FALSE(PeerLinkViewOf(LinkIn(phase), false).show_retry) << static_cast<int>(phase);
  }
}

TEST(PeerLinkViewTest, ReachingIsConnectingAndIdleIsReady) {
  EXPECT_EQ(PeerLinkViewOf(LinkIn(PeerLinkPhase::Reaching), false).path_kind, ThreadPeerPathKind::Connecting);
  EXPECT_EQ(PeerLinkViewOf(LinkIn(PeerLinkPhase::Idle), false).path_kind, ThreadPeerPathKind::Ready);
}

TEST(PeerLinkViewTest, NoDirectLinkGoesViaTheRelayWhereOneCarriesElseFails) {
  const ThreadPeerLinkView relayed = PeerLinkViewOf(LinkIn(PeerLinkPhase::Unavailable), true);
  EXPECT_EQ(relayed.path_kind, ThreadPeerPathKind::ViaRelay);
  EXPECT_TRUE(relayed.relay_available);
  EXPECT_EQ(PeerLinkViewOf(LinkIn(PeerLinkPhase::Unavailable), false).path_kind, ThreadPeerPathKind::Failed);
}

TEST(PeerLinkViewTest, TheViewCarriesNoReason) {
  EXPECT_TRUE(PeerLinkViewOf(LinkIn(PeerLinkPhase::Waiting), false).detail.empty());
}

} // namespace
} // namespace pp::messaging
