#include "messaging/attachments/AmpChatBlobTransport.h"
#include "messaging/hub/AmpChatHistoryTransport.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/TrafficClass.h"

#include <gtest/gtest.h>

// pp-specs traffic-classes TC001–TC002: history is Catchup (Amp's Background, it waits while a call is on) and a chat's
// file is a WantedFile (the bulk channel's ForegroundTransfer), on both sides. Pins today's classes.

namespace pp::messaging {
namespace {

using pp::amp::EffectiveTrafficClass;
using pp::amp::TrafficClass;

TEST(MessagingTrafficClassesTest, HistoryIsBackground) {
  EXPECT_EQ(EffectiveTrafficClass(AmpChatHistoryTransport::OpenPolicy()), TrafficClass::Background);
  EXPECT_EQ(EffectiveTrafficClass(AmpChatHistoryTransport::InboundPolicy()), TrafficClass::Background);
}

TEST(MessagingTrafficClassesTest, ChatFilesAreForegroundTransfers) {
  EXPECT_EQ(EffectiveTrafficClass(AmpChatBlobTransport::OpenPolicy()), TrafficClass::ForegroundTransfer);
  EXPECT_EQ(EffectiveTrafficClass(AmpChatBlobTransport::InboundPolicy()), TrafficClass::ForegroundTransfer);
  EXPECT_TRUE(AmpChatBlobTransport::OpenPolicy().read_once);
  EXPECT_FALSE(AmpChatBlobTransport::InboundPolicy().read_once);
}

} // namespace
} // namespace pp::messaging
