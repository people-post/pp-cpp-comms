// Messaging's kinds are declared (delivery's MessageKinds): its families own them, and derive their lane ages.
#include "messaging/CardAsk.h"
#include "messaging/CopyAsk.h"
#include "messaging/FileAsk.h"
#include "messaging/SentCopy.h"

#include "delivery/types/MessageKinds.h"

#include <gtest/gtest.h>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

void ExpectOwns(const SystemControlFamily& family, MessageCategory category, int64_t lane_age_ms) {
  SCOPED_TRACE(family.name);
  ASSERT_FALSE(family.kinds.empty());
  for (const std::string& wire : family.kinds) {
    const MessageKind* kind = FindMessageKind(wire);
    ASSERT_NE(kind, nullptr) << wire << " not declared";
    EXPECT_EQ(kind->owner, family.name);
    EXPECT_EQ(kind->category, category);
  }
  EXPECT_EQ(family.lane_max_age_ms, lane_age_ms);
}

TEST(MessagingKindsTest, ItsFamiliesOwnDeclaredKinds) {
  constexpr int64_t kHour = 60 * 60 * 1000;
  ExpectOwns(card_ask::MakeFamily([](std::string, std::string) {}), MessageCategory::Ask, kHour);
  ExpectOwns(copy_ask::MakeFamily([](CopyAsk, std::string) {}), MessageCategory::Ask, kHour);
  ExpectOwns(file_ask::MakeAskFamily([](FileAsk, std::string) {}), MessageCategory::Ask, kWeekLaneMaxAgeMs);
  ExpectOwns(file_ask::MakeOfferFamily([](FileOffer, std::string) {}), MessageCategory::Ask, kWeekLaneMaxAgeMs);
}

TEST(MessagingKindsTest, ASentCopyAndAReadFailureAreDeclared) {
  const MessageKind* copy = FindMessageKind(kSentCopyControlType);
  ASSERT_NE(copy, nullptr);
  EXPECT_EQ(copy->audience, MessageAudience::OwnDevices);
  EXPECT_EQ(RelayTtlSecondsOf(*copy), 0) << "history for a sibling off for days: the relay's full window";
  const MessageKind* failure = FindMessageKind("receive_failure");
  ASSERT_NE(failure, nullptr);
  EXPECT_EQ(failure->local, LocalScope::Device) << "what this device could not read";
}

} // namespace
} // namespace pp::messaging
