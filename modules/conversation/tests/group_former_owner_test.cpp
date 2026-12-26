// Whom a device follows once the group was handed on: the owner a later hand-over leads to, whatever a former one signs
// or signed before, and by whatever epoch.
#include "conversation/GroupMembershipApply.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/tests/GroupChangeTestKit.h"

#include <gtest/gtest.h>

#include <limits>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using test::kGroupId;
using test::kNowMs;
using test::Named;
using test::Person;
using test::Row;
namespace grs = group_roster_sync;

class GroupFormerOwnerTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_TRUE(store.ListThreads());
    GroupMetadata metadata;
    metadata.group_id = kGroupId;
    metadata.owner_identity = alice.Id();
    metadata.roster_epoch = 1;
    ASSERT_TRUE(roster.UpsertMetadata(metadata));
    ASSERT_TRUE(Takes(Says(alice, 5, "Begun")));
  }

  static GroupOwnerTransfer Hands(Person& from, Person& to, const uint64_t epoch) {
    return group_roster_statement::SignTransfer(from, from.Key(), kGroupId, to.Id(), epoch).value();
  }

  GroupRosterStatement Says(Person& owner, const uint64_t epoch, const std::string& title,
                            std::vector<GroupOwnerTransfer> chain = {}, const bool dissolved = false) {
    GroupRosterStatement draft;
    draft.roster_epoch = epoch;
    draft.members = {Row(me.Id())};
    for (Person* p : {&alice, &bob, &carol}) {
      draft.members.push_back(Row(p->Id(), p == &owner ? MemberRole::Owner : MemberRole::Member));
    }
    draft.title = title;
    draft.title_version = epoch;
    draft.owner_chain = std::move(chain);
    draft.dissolved = dissolved;
    return test::SignedStatement(owner, draft);
  }

  bool Takes(const GroupRosterStatement& statement) {
    const auto kept = grs::KeepAndCatchUp(roster, statement, {}, kNowMs);
    return kept && *kept;
  }

  /** `owner_transferred` from the owner known here. */
  void HearsOfHandOver(Person& from, Person& to, const uint64_t epoch) {
    ASSERT_TRUE(ApplyOwnerTransferredToRoster(
        roster, {.group_id = kGroupId, .new_owner_identity = to.Id(), .roster_epoch = epoch}, from.Id()));
  }

  void SaidOnlyTheEpoch(const uint64_t epoch) {
    GroupMetadata metadata = Now();
    metadata.roster_epoch = epoch;
    ASSERT_TRUE(roster.UpsertMetadata(metadata));
  }

  GroupMetadata Now() { return roster.LoadMetadata(kGroupId).value().value(); }

  void Follows(Person& owner, const std::string& title, const uint64_t epoch) {
    EXPECT_EQ(Now().owner_identity, owner.Id());
    EXPECT_EQ(Now().title, title);
    EXPECT_EQ(Now().roster_epoch, epoch);
    EXPECT_EQ(roster.FindMember(kGroupId, owner.Id()).value()->role, MemberRole::Owner);
  }

  Person& alice = Named("alice");
  Person& bob = Named("bob");
  Person& carol = Named("carol");
  Person& me = Named("me");
  InMemoryConversationStore store;
  InMemoryGroupRosterStore roster{store};
};

constexpr uint64_t kLastEpoch = std::numeric_limits<int64_t>::max();

TEST_F(GroupFormerOwnerTest, TheNewOwnersStatementIsFollowedWhateverEpochTheFormerOneSaid) {
  for (const uint64_t epoch : {uint64_t{70}, kLastEpoch}) {
    ASSERT_TRUE(Takes(Says(alice, epoch, "Late"))); // this device does not know yet that Alice handed on
  }
  ASSERT_TRUE(Takes(Says(bob, 60, "Bob's", {Hands(alice, bob, 10)})));
  Follows(bob, "Bob's", 60);
  EXPECT_FALSE(Takes(Says(alice, kLastEpoch, "Late again")));
  ASSERT_TRUE(Takes(Says(bob, 61, "Bob's second", {Hands(alice, bob, 10)})));
  Follows(bob, "Bob's second", 61);
}

TEST_F(GroupFormerOwnerTest, SoIsItWhenOnlyAnEventSaidTheEpoch) {
  SaidOnlyTheEpoch(9000);
  ASSERT_TRUE(Takes(Says(bob, 60, "Bob's", {Hands(alice, bob, 10)})));
  Follows(bob, "Bob's", 60);
}

TEST_F(GroupFormerOwnerTest, AStatementKeptAndNotAppliedYetIsFollowedByTheNextOne) {
  const GroupOwnerTransfer to_bob = Hands(alice, bob, 10);
  ASSERT_TRUE(*grs::KeepStatement(roster, Says(bob, 60, "Bob's", {to_bob}))); // and the app ended before ApplyView
  EXPECT_EQ(Now().owner_identity, bob.Id()) << "the owner known is the held statement's at once";
  ASSERT_TRUE(Takes(Says(bob, 61, "Bob's second", {to_bob})));
  Follows(bob, "Bob's second", 61);
}

TEST_F(GroupFormerOwnerTest, SoIsOneThatWasKeptWithoutItsOwner) {
  const GroupOwnerTransfer to_bob = Hands(alice, bob, 10);
  const GroupMetadata before = Now();
  ASSERT_TRUE(*grs::KeepStatement(roster, Says(bob, 60, "Bob's", {to_bob})));
  GroupMetadata metadata = Now(); // as a store may have it from an earlier build
  metadata.owner_identity = before.owner_identity;
  metadata.roster_epoch = before.roster_epoch;
  ASSERT_TRUE(roster.UpsertMetadata(metadata));
  ASSERT_TRUE(Takes(Says(bob, 61, "Bob's second", {to_bob})));
  Follows(bob, "Bob's second", 61);
}

TEST_F(GroupFormerOwnerTest, AnOlderStatementOfTheOwnerKnownStillChangesNothing) {
  SaidOnlyTheEpoch(8); // an event of Alice's applied, its statement not kept
  ASSERT_TRUE(Takes(Says(alice, 7, "Between")));
  EXPECT_EQ(Now().title, "Begun");
  EXPECT_EQ(Now().roster_epoch, 8u);
}

TEST_F(GroupFormerOwnerTest, AHandOverFromBeforeTheGroupCameBackLeadsNowhere) {
  const GroupOwnerTransfer to_bob = Hands(alice, bob, 10);
  // Alice's again; what her statement carries begins after Bob handed on.
  ASSERT_TRUE(Takes(Says(alice, 50, "Alice's again", {Hands(carol, alice, 40)})));
  for (const uint64_t epoch : {uint64_t{20}, uint64_t{100}}) {
    EXPECT_FALSE(Takes(Says(bob, epoch, "Bob's", {to_bob})));
    EXPECT_FALSE(ApplyDissolvedStatement(roster, Says(bob, epoch, "Bob's", {to_bob}, true), me.Id()));
  }
  Follows(alice, "Alice's again", 50);
  EXPECT_EQ(Now().sync_state, GroupSyncState::Active);

  ASSERT_TRUE(Takes(Says(alice, 70, "Alice's last", {Hands(carol, alice, 40)})));
  grs::GroupViewApplied applied;
  const GroupRosterStatement bobs = Says(bob, 60, "Bob's", {Hands(alice, bob, 55)});
  ASSERT_TRUE(*grs::KeepAndCatchUp(roster, bobs, {}, kNowMs, &applied))
      << "one since then does, whatever she said last";
  EXPECT_EQ(applied.new_title, "Bob's") << "the chat's follows";
  Follows(bob, "Bob's", 60);
}

TEST_F(GroupFormerOwnerTest, NorBeforeTheStatementOfTheOwnerItCameBackToIsHere) {
  const GroupOwnerTransfer to_bob = Hands(alice, bob, 10);
  ASSERT_TRUE(Takes(Says(bob, 30, "Bob's", {to_bob})));
  HearsOfHandOver(bob, alice, 40);
  ASSERT_EQ(Now().owner_identity, alice.Id());
  for (const uint64_t epoch : {uint64_t{35}, uint64_t{100}}) {
    EXPECT_FALSE(Takes(Says(bob, epoch, "Bob's still", {to_bob})));
    EXPECT_FALSE(ApplyDissolvedStatement(roster, Says(bob, epoch, "Bob's still", {to_bob}, true), me.Id()));
  }
  EXPECT_EQ(Now().owner_identity, alice.Id());
  EXPECT_EQ(Now().sync_state, GroupSyncState::Active);

  SaidOnlyTheEpoch(9000); // whatever Alice's events said: she handed on at 45
  ASSERT_TRUE(Takes(Says(carol, 60, "Carol's", {Hands(alice, carol, 45)})));
  Follows(carol, "Carol's", 60);
}

TEST_F(GroupFormerOwnerTest, TheNewOwnersDissolveEndsTheGroupWhateverEpochTheFormerOneSaid) {
  ASSERT_TRUE(Takes(Says(alice, 70, "Late")));
  EXPECT_FALSE(ApplyDissolvedStatement(roster, Says(alice, 69, "Late", {}, true), me.Id()))
      << "of the owner known: older than the roster held";
  const auto ended = ApplyDissolvedStatement(roster, Says(bob, 60, "Bob's", {Hands(alice, bob, 10)}, true), me.Id());
  ASSERT_TRUE(ended) << ended.error().message;
  EXPECT_TRUE(ended->applied);
  EXPECT_EQ(Now().sync_state, GroupSyncState::Dissolved);
}

} // namespace
} // namespace pp::conversation
