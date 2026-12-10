#include "delivery/AmpAccountCardTransport.h"
#include "delivery/AmpDirectChatTransport.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/TrafficClass.h"

#include <gtest/gtest.h>

// pp-specs traffic-classes TC001–TC002: the products name their channels' classes. Chat and card exchange are Messages
// (tier 2, after a call's audio and control), the same on the side that answers.

namespace pp::delivery {
namespace {

TEST(TrafficClassesTest, ChatAndCardsAreMessages) {
  using pp::amp::EffectiveTrafficClass;
  using pp::amp::TrafficClass;
  EXPECT_EQ(EffectiveTrafficClass(AmpDirectChatTransport::OpenPolicy()), TrafficClass::Messages);
  EXPECT_EQ(EffectiveTrafficClass(AmpDirectChatTransport::InboundPolicy()), TrafficClass::Messages);
  EXPECT_EQ(EffectiveTrafficClass(AmpAccountCardTransport::OpenPolicy()), TrafficClass::Messages);
  EXPECT_EQ(EffectiveTrafficClass(AmpAccountCardTransport::InboundPolicy()), TrafficClass::Messages);
  EXPECT_FALSE(AmpDirectChatTransport::InboundPolicy().read_once) << "still an inbound reply's policy";
}

} // namespace
} // namespace pp::delivery
