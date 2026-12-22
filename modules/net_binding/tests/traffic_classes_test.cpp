#include "net_binding/AmpAccountCardTransport.h"
#include "net_binding/AmpDirectChatTransport.h"
#include "net_binding/AmpLane.h"
#include "net_binding/AmpRelayTransport.h"
#include "net_binding/AmpRelayWatch.h"
#include "net_binding/AmpStoreChannel.h"
#include "delivery/IAccountCardExchange.h"
#include "delivery/IRelayWatch.h"
#include "delivery/RelayClients.h"
#include "delivery/types/IDirectMessageClient.h"
#include "delivery/types/Lane.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/TrafficClass.h"

#include <gtest/gtest.h>

// pp-specs traffic-classes TC001–TC002: the products name their channels' classes. Records name a lane per port; the
// binding maps each lane to Amp's class. These pin today's classes, so the lanes change nothing on the wire.

namespace pp::delivery {
namespace {

using pp::amp::EffectiveTrafficClass;
using pp::amp::TrafficClass;

TEST(TrafficClassesTest, EachLaneKeepsTodaysClass) {
  EXPECT_EQ(AmpTrafficClassOf(Lane::Messages), TrafficClass::Messages);
  EXPECT_EQ(AmpTrafficClassOf(Lane::RelayService), TrafficClass::Control);
  EXPECT_EQ(AmpTrafficClassOf(Lane::WantedFile), TrafficClass::ForegroundTransfer);
  EXPECT_EQ(AmpTrafficClassOf(Lane::Catchup), TrafficClass::Background);
}

TEST(TrafficClassesTest, EachPortNamesItsLane) {
  EXPECT_EQ(IDirectMessageClient::kLane, Lane::Messages);
  EXPECT_EQ(IAccountCardExchange::kLane, Lane::Messages);
  EXPECT_EQ(IChatHistoryPeerClient::kLane, Lane::Catchup);
  EXPECT_EQ(IChatBlobPeerClient::kLane, Lane::WantedFile);
  EXPECT_EQ(kRelayTransportLane, Lane::RelayService);
  EXPECT_EQ(IRelayWatch::kLane, Lane::RelayService);
  EXPECT_EQ(kStoreChannelLane, Lane::WantedFile);
}

TEST(TrafficClassesTest, ChatAndCardsAreMessages) {
  EXPECT_EQ(EffectiveTrafficClass(AmpDirectChatTransport::OpenPolicy()), TrafficClass::Messages);
  EXPECT_EQ(EffectiveTrafficClass(AmpDirectChatTransport::InboundPolicy()), TrafficClass::Messages);
  EXPECT_EQ(EffectiveTrafficClass(AmpAccountCardTransport::OpenPolicy()), TrafficClass::Messages);
  EXPECT_EQ(EffectiveTrafficClass(AmpAccountCardTransport::InboundPolicy()), TrafficClass::Messages);
  EXPECT_FALSE(AmpDirectChatTransport::InboundPolicy().read_once) << "still an inbound reply's policy";
}

TEST(TrafficClassesTest, RelayServiceIsControlAndTheStoreIsAForegroundTransfer) {
  // Today's classes were their channels' defaults (the control channel's, the bulk channel's); the lane names them.
  EXPECT_EQ(EffectiveTrafficClass(RelayCallPolicy()), TrafficClass::Control);
  EXPECT_EQ(EffectiveTrafficClass(RelayCallPolicy()), pp::amp::DefaultTrafficClass(RelayCallPolicy().cls));
  EXPECT_EQ(EffectiveTrafficClass(RelayWatchPolicy()), TrafficClass::Control);
  EXPECT_EQ(EffectiveTrafficClass(RelayWatchPolicy()), pp::amp::DefaultTrafficClass(RelayWatchPolicy().cls));
  EXPECT_EQ(EffectiveTrafficClass(RelayStoreChannelPolicy()), TrafficClass::ForegroundTransfer);
  EXPECT_EQ(EffectiveTrafficClass(RelayStoreChannelPolicy()),
            pp::amp::DefaultTrafficClass(RelayStoreChannelPolicy().cls));
}

} // namespace
} // namespace pp::delivery
