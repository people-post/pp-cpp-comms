// The owner hands the group on and leaves it: as often as a statement can say it (G027), then only to one past owner.
#include "conversation/hub/tests/GroupFlowKit.h"

#include <gtest/gtest.h>

#include <deque>
#include <memory>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using flow_test::kGroup;
using flow_test::Party;
using flow_test::Sent;
using test::Person;
namespace grs = group_roster_sync;

class HandOverTest : public ::testing::Test {
protected:
  /** Alice owns the group after `times` hand-overs, by `people` in turn. The first of them is back in it, and so is `bob`. */
  void HandedOn(const size_t times, const size_t people) {
    alice.Knows(alice, {&alice});
    GroupRosterStatement s{.group_id = kGroup, .roster_epoch = 20, .title = "Hikers", .title_version = 1};
    for (size_t n = 0; n < people; ++n) {
      before.push_back(std::make_unique<Person>("before" + std::to_string(n)));
    }
    for (size_t n = 0; n < times; ++n) {
      Person& from = *before[n % people];
      const std::string to = n + 1 < times ? before[(n + 1) % people]->Id() : alice.id;
      s.owner_chain.push_back(group_roster_statement::SignTransfer(from, from.Key(), kGroup, to, n + 1).value());
    }
    s.members = {
        {.identity = alice.id, .role = MemberRole::Owner}, {.identity = bob.Id()}, {.identity = before[0]->Id()}};
    alice.Hears(alice.Signs(std::move(s)));
  }

  std::deque<Sent> mail_;
  std::shared_ptr<content::testing::InMemoryStoreRelay> relay_ = content::testing::InMemoryStoreRelay::Make();
  Party alice{"alice", mail_, relay_};
  Person bob{"bob"};
  std::vector<std::unique_ptr<Person>> before;
};

TEST_F(HandOverTest, UpToTheMostItGoesToAnyone) {
  HandedOn(grs::kMaxHandOversKept - 1, grs::kMaxHandOversKept - 1);
  EXPECT_EQ(alice.groups.HandOverOf(kGroup).value(), grs::GroupHandOver{});
  EXPECT_TRUE(alice.groups.LeaveAsOwner(kGroup, bob.Id()));
  EXPECT_EQ(alice.Metadata().owner_identity, bob.Id());
}

// Counted is what a statement has to carry: of two people's hand-overs the last of each, however many the one held has.
TEST_F(HandOverTest, HandOversThatNoStatementNeedsAreNotCounted) {
  HandedOn(grs::kMaxHandOversKept + 2, 2);
  EXPECT_EQ(alice.groups.HandOverOf(kGroup).value(), grs::GroupHandOver{});
  EXPECT_TRUE(alice.groups.LeaveAsOwner(kGroup, bob.Id()));
  EXPECT_EQ(alice.Metadata().owner_identity, bob.Id());
}

TEST_F(HandOverTest, AtTheMostItGoesOnlyToThePastOwnerAtTheBeginningAndARefusalWritesNothing) {
  HandedOn(grs::kMaxHandOversKept, grs::kMaxHandOversKept);
  const grs::GroupHandOver choice = alice.groups.HandOverOf(kGroup).value();
  EXPECT_FALSE(choice.to_anyone);
  EXPECT_EQ(choice.only_to, before[0]->Id());

  const GroupMetadata held = alice.Metadata();
  mail_.clear();
  const auto refused = alice.groups.LeaveAsOwner(kGroup, bob.Id());
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error().message, kGroupHandOverAtMostError);
  EXPECT_EQ(alice.Metadata().owner_identity, alice.id);
  EXPECT_EQ(alice.Metadata().roster_epoch, held.roster_epoch);
  EXPECT_EQ(alice.roster.ListMembers(kGroup)->size(), 3u);
  EXPECT_TRUE(mail_.empty());

  EXPECT_TRUE(alice.groups.LeaveAsOwner(kGroup, before[0]->Id()));
  EXPECT_EQ(alice.Metadata().owner_identity, before[0]->Id());
}

} // namespace
} // namespace pp::conversation
