// The bounds on a change (group_change::CheckShape) at a device: what is not within them is not held, one held from before
// goes, and the owner's next statement keeps to them.
#include "conversation/GroupRosterSync.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/tests/GroupChangeTestKit.h"

#include "common/ValueJson.h"
#include "core/people/CardKeys.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using test::kGroupId;
using test::kNowMs;
using test::Named;
using test::Person;
namespace grc = group_change;
namespace grs = group_roster_sync;

class GroupChangeBoundsTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_TRUE(threads_.ListThreads());
    for (Person* p : {&alice, &carol, &dave}) {
      book.Hold(p->Card());
    }
    GroupMetadata metadata;
    metadata.group_id = kGroupId;
    metadata.owner_identity = alice.Id();
    ASSERT_TRUE(roster.UpsertMetadata(metadata));
  }

  void Hears(GroupRosterStatement statement) {
    statement.roster_epoch = std::max<uint64_t>(statement.roster_epoch, 5);
    ASSERT_TRUE(grs::KeepAndCatchUp(roster, test::SignedStatement(alice, statement), book.Lookup(), kNowMs));
  }
  GroupRosterStatement Start() {
    GroupRosterStatement s;
    s.roster_epoch = 5;
    s.title = "Hikers";
    s.title_version = 1;
    s.members = {test::Row(alice.Id(), MemberRole::Owner), test::Row(carol.Id()), test::Row(dave.Id())};
    return s;
  }
  grs::ChangeHeld Hold(const GroupChange& c) { return grs::HoldChange(roster, c, book.Lookup(), kNowMs).value(); }
  std::vector<std::string> Members() {
    std::vector<std::string> ids;
    const auto members = roster.ListMembers(kGroupId).value();
    for (const GroupRosterMember& m : members) {
      ids.push_back(m.member_identity);
    }
    return ids;
  }
  /** The owner's next statement. */
  GroupRosterStatement Next(grs::OwnerDraftLeftOut* left_out = nullptr) {
    std::vector<GroupRosterStatementMember> rows;
    const auto members = roster.ListMembers(kGroupId).value();
    for (const GroupRosterMember& m : members) {
      rows.push_back({m.member_identity, m.role, m.joined_at, m.added_by});
    }
    return grs::OwnerDraft(roster, **roster.LoadMetadata(kGroupId), rows, {}, {}, alice.Id(), alice.Key(),
                           book.Lookup(), kNowMs, nullptr, left_out);
  }
  /** As a device signs it, whatever its shape (Sign refuses one out of bounds). */
  static GroupChange SignedAnyway(const Person& who, GroupChange c) {
    c.signer_device = who.Device().peer_id;
    c.signature_b64 = TypedSignatureB64(who.Device().Sign(grc::SignBytes(c)).value()).value();
    return c;
  }

  InMemoryConversationStore threads_;
  InMemoryGroupRosterStore roster{threads_};
  test::CardBook book;
  Person& alice = Named("alice");
  Person& carol = Named("carol");
  Person& dave = Named("dave");
  const std::string no_account = "account:" + std::string(1000, 'x');
};

TEST_F(GroupChangeBoundsTest, AChangeOutOfBoundsIsNotHeld) {
  Hears(Start());
  GroupChange add = carol.Add("account:erin");
  add.member = no_account;
  GroupChange link = carol.LinkAdd("link");
  link.link_id = std::string(1000, 'x');
  for (const GroupChange& c : {SignedAnyway(carol, add), SignedAnyway(carol, link)}) {
    EXPECT_EQ(Hold(c), grs::ChangeHeld::Refused) << grc::KindToString(c.kind);
  }
  EXPECT_EQ(Hold(carol.Add("account:erin")), grs::ChangeHeld::Proved);
  EXPECT_EQ(Hold(carol.LinkAdd("link")), grs::ChangeHeld::Proved);
}

TEST_F(GroupChangeBoundsTest, OneHeldFromBeforeGoesAndWhatItBroughtInToo) {
  Hears(Start());
  GroupChange add = carol.Add("account:erin");
  add.member = no_account;
  add = SignedAnyway(carol, add);
  ASSERT_TRUE(roster.UpsertGroupChange(
      {.group_id = kGroupId, .change_id = grc::Id(add), .change_json = DumpJson(grc::ToJson(add))}));
  ASSERT_TRUE(roster.UpsertMember(kGroupId, {.member_identity = no_account, .role = MemberRole::Member}));
  ASSERT_TRUE(grs::ApplyView(roster, kGroupId, book.Lookup(), kNowMs));
  EXPECT_TRUE(roster.ListGroupChanges(kGroupId).value().empty());
  EXPECT_EQ(Members().size(), 3u);
}

TEST_F(GroupChangeBoundsTest, TheOwnersNextStatementKeepsToTheBounds) {
  GroupRosterStatement before = Start(); // by an app without the bounds
  before.members.push_back(test::Row(no_account));
  before.removed = {{.identity = no_account + "2", .removal = std::string(64, 'a'), .removed_by = alice.Id()},
                    {.identity = "account:mallory", .removal = std::string(64, 'b'), .removed_by = alice.Id()}};
  const auto link = [&](const std::string& id, const std::string& hash) {
    return GroupInviteLink{.link_id = id, .secret_hash = hash, .maker = carol.Id(), .expires_at = kNowMs + 1000};
  };
  before.links = {link("good", "hash"), link(std::string(1000, 'x'), "hash"), link("bad", std::string(1000, 'x'))};
  Hears(before);
  ASSERT_EQ(Members().size(), 4u) << "a statement is taken as it is";
  grs::OwnerDraftLeftOut left_out;
  const GroupRosterStatement next = Next(&left_out);
  EXPECT_EQ(next.roster_epoch, before.roster_epoch + 1) << "it says something new";
  EXPECT_FALSE(next.Lists(no_account));
  EXPECT_EQ(next.members.size(), 3u);
  ASSERT_EQ(next.removed.size(), 1u);
  EXPECT_EQ(next.removed.front().identity, "account:mallory") << "a removal of who can be an account stands";
  ASSERT_EQ(next.links.size(), 1u);
  EXPECT_EQ(next.links.front().link_id, "good");
  EXPECT_EQ(left_out.past_bounds, 4u) << "a member, a removed account, two links";
  EXPECT_EQ(left_out.links_for_room, 0u);
  Hears(next);
  EXPECT_EQ(Members().size(), 3u);
  Next(&left_out);
  EXPECT_EQ(left_out.past_bounds, 0u) << "said once: the next has nothing to leave out";
}

} // namespace
} // namespace pp::conversation
