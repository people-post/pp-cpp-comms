#include "conversation/types/LiveInvitePolicy.h"

#include <gtest/gtest.h>

#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

// The stored names are released data (the preference "who can call me"): pinned both ways.
TEST(LiveInvitePolicy, TheStoredNamesAreUnchanged) {
  EXPECT_EQ(std::string(LiveInvitePolicyName(LiveInvitePolicy::Everyone)), "everyone");
  EXPECT_EQ(std::string(LiveInvitePolicyName(LiveInvitePolicy::Contacts)), "contacts_only");
  EXPECT_EQ(std::string(LiveInvitePolicyName(LiveInvitePolicy::Nobody)), "nobody");
  EXPECT_EQ(LiveInvitePolicyFromName("everyone", LiveInvitePolicy::Nobody), LiveInvitePolicy::Everyone);
  EXPECT_EQ(LiveInvitePolicyFromName("contacts_only", LiveInvitePolicy::Nobody), LiveInvitePolicy::Contacts);
  EXPECT_EQ(LiveInvitePolicyFromName("nobody", LiveInvitePolicy::Everyone), LiveInvitePolicy::Nobody);
}

TEST(LiveInvitePolicy, AnUnknownNameReadsAsTheFallback) {
  EXPECT_EQ(LiveInvitePolicyFromName("", LiveInvitePolicy::Everyone), LiveInvitePolicy::Everyone);
  EXPECT_EQ(LiveInvitePolicyFromName("contacts", LiveInvitePolicy::Nobody), LiveInvitePolicy::Nobody);
  EXPECT_EQ(LiveInvitePolicyFromName("Everyone", LiveInvitePolicy::Contacts), LiveInvitePolicy::Contacts);
}

} // namespace
} // namespace pp::conversation
