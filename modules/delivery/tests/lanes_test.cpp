#include "delivery/IAccountCardExchange.h"
#include "delivery/IRelayWatch.h"
#include "delivery/RelayClients.h"
#include "delivery/types/IDirectMessageClient.h"
#include "delivery/types/Lane.h"

#include <gtest/gtest.h>

// pp-specs traffic-classes TC001: each records port names the lane its traffic takes (net_binding maps the lanes to
// Amp's classes and pins them).

namespace pp::delivery {
namespace {

TEST(TrafficClassesTest, EachPortNamesItsLane) {
  EXPECT_EQ(IDirectMessageClient::kLane, Lane::Messages);
  EXPECT_EQ(IAccountCardExchange::kLane, Lane::Messages);
  EXPECT_EQ(IChatHistoryPeerClient::kLane, Lane::Catchup);
  EXPECT_EQ(IChatBlobPeerClient::kLane, Lane::WantedFile);
  EXPECT_EQ(kRelayTransportLane, Lane::RelayService);
  EXPECT_EQ(IRelayWatch::kLane, Lane::RelayService);
  EXPECT_EQ(kStoreChannelLane, Lane::WantedFile);
}

} // namespace
} // namespace pp::delivery
