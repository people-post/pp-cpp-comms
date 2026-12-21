// Call control's kinds are declared (delivery's MessageKinds): Signals on the two-minute tier, and the summary's line.
#include "calls/CallControlFamily.h"
#include "calls/CallTypes.h"

#include "delivery/types/MessageKinds.h"

#include <gtest/gtest.h>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

TEST(CallKindsTest, EveryCallControlTypeIsDeclaredAndTheFamilyOwnsIt) {
  const SystemControlFamily family = MakeCallControlFamily({});
  for (int type = static_cast<int>(CallControlType::CallInvite);
       type <= static_cast<int>(CallControlType::CallGroupRelay); ++type) {
    const std::string wire = CallControlTypeToWire(static_cast<CallControlType>(type));
    SCOPED_TRACE(wire);
    const MessageKind* kind = FindMessageKind(wire);
    ASSERT_NE(kind, nullptr) << "not declared";
    EXPECT_EQ(kind->owner, family.name);
    EXPECT_NE(std::find(family.kinds.begin(), family.kinds.end(), wire), family.kinds.end());
    if (static_cast<CallControlType>(type) == CallControlType::CallSummary) {
      EXPECT_EQ(kind->category, MessageCategory::Fact);
      EXPECT_EQ(CarrierOf(*kind), MessageCarrier::Stream);
    } else {
      EXPECT_EQ(kind->category, MessageCategory::Signal);
      EXPECT_EQ(RelayTtlSecondsOf(*kind), 120) << "a live session's tier";
    }
  }
  EXPECT_EQ(family.lane_max_age_ms, 2 * 60 * 1000) << "taken up to two minutes old: as long as the relay keeps it";
}

} // namespace
} // namespace pp::calls
