// The conversation's kinds are declared (delivery's MessageKinds): a group's events, its roster checks, a link's join.
#include "conversation/GroupLinkJoin.h"
#include "conversation/GroupLinkJoinFamily.h"
#include "conversation/GroupRosterSyncFamily.h"
#include "conversation/types/GroupTypes.h"

#include "delivery/types/MessageKinds.h"

#include <gtest/gtest.h>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

TEST(ConversationKindsTest, EveryMembershipTypeIsDeclared) {
  for (int type = static_cast<int>(GroupMembershipControlType::GroupInvite);
       type <= static_cast<int>(GroupMembershipControlType::GroupChange); ++type) {
    const auto control = static_cast<GroupMembershipControlType>(type);
    const std::string wire = GroupMembershipControlTypeToWire(control);
    SCOPED_TRACE(wire);
    const MessageKind* kind = FindMessageKind(wire);
    ASSERT_NE(kind, nullptr) << "not declared";
    if (control == GroupMembershipControlType::GroupRosterRequest ||
        control == GroupMembershipControlType::GroupRosterReply ||
        control == GroupMembershipControlType::GroupDissolvedSibling) {
      EXPECT_EQ(kind->owner, kGroupRosterSyncFamily);
      EXPECT_EQ(CarrierOf(*kind), MessageCarrier::Lane);
    } else if (kind->category == MessageCategory::Fact) {
      EXPECT_EQ(CarrierOf(*kind), MessageCarrier::Stream) << "released on the stream: its wire stays";
      EXPECT_TRUE(kind->released);
    } else {
      EXPECT_EQ(kind->category, MessageCategory::LocalLine) << "written here, never sent";
    }
  }
}

TEST(ConversationKindsTest, TheLinkJoinFamilyOwnsItsDeclaredAsks) {
  const SystemControlFamily family = MakeGroupLinkJoinFamily([] { return std::optional<std::string>(); }, {});
  ASSERT_EQ(family.kinds.size(), 4u);
  for (const std::string& wire : family.kinds) {
    SCOPED_TRACE(wire);
    const MessageKind* kind = FindMessageKind(wire);
    ASSERT_NE(kind, nullptr);
    EXPECT_EQ(kind->owner, family.name);
    EXPECT_EQ(kind->category, MessageCategory::Ask);
  }
  EXPECT_EQ(family.lane_max_age_ms, 10 * 60 * 1000) << "a join is live: the joiner stops waiting";
}

} // namespace
} // namespace pp::conversation
