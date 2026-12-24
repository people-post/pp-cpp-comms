// What a removal and a leave keep of the changes their member signed (R3): those that count on the roster the drafting
// device holds. The people a removed member brought in stay; what does not count is not listed.
#include "conversation/GroupRosterSync.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/tests/GroupChangeTestKit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using test::kGroupId;
using test::kNowMs;
using test::Named;
using test::Person;
using test::Row;
using Ids = std::vector<std::string>;
namespace grc = group_change;
namespace grs = group_roster_sync;

/** Alice owns; Bob and Dave are admins; Carol and Erin are members; Frank is outside. One device's store. */
class GroupRemovalKeepsTest : public ::testing::TestWithParam<GroupPreset> {
protected:
  void SetUp() override {
    for (Person* p : {&alice, &bob, &carol, &dave, &erin, &frank}) {
      book.Hold(p->Card());
    }
    ASSERT_TRUE(threads.ListThreads());
    roster = std::make_unique<InMemoryGroupRosterStore>(threads);
  }

  void Hold(const GroupPreset preset, const uint64_t epoch = 5) {
    GroupRosterStatement s;
    s.roster_epoch = epoch;
    s.preset = preset;
    s.title = "Hikers";
    s.title_version = 1;
    s.members = {Row(alice.Id(), MemberRole::Owner), Row(bob.Id(), MemberRole::Admin),
                 Row(dave.Id(), MemberRole::Admin), Row(carol.Id()), Row(erin.Id())};
    GroupMetadata metadata;
    metadata.group_id = kGroupId;
    metadata.owner_identity = alice.Id();
    metadata.roster_epoch = epoch;
    metadata.policy.preset = preset;
    ASSERT_TRUE(roster->UpsertMetadata(metadata));
    ASSERT_TRUE(*grs::KeepStatement(*roster, test::SignedStatement(alice, s)));
    ASSERT_TRUE(grs::ApplyView(*roster, kGroupId, book.Lookup(), kNowMs));
  }

  GroupRosterView Take(const GroupChange& change) {
    auto received = grs::ReceiveChange(*roster, change, book.Lookup(), kNowMs);
    EXPECT_TRUE(received && received->applied.view);
    return received && received->applied.view ? *received->applied.view : GroupRosterView{};
  }

  GroupChange Removes(const Person& who, const Person& member) {
    auto draft =
        grs::DraftRemove(*roster, kGroupId, who.Id(), who.Device().peer_id, member.Id(), book.Lookup(), kNowMs);
    EXPECT_TRUE(draft) << draft.error().message;
    return who.Signed(*draft);
  }

  static Ids Sorted(Ids ids) {
    std::sort(ids.begin(), ids.end());
    return ids;
  }

  Person& alice = Named("alice");
  Person& bob = Named("bob");
  Person& carol = Named("carol");
  Person& dave = Named("dave");
  Person& erin = Named("erin");
  Person& frank = Named("frank");
  test::CardBook book;
  InMemoryConversationStore threads;
  std::unique_ptr<InMemoryGroupRosterStore> roster;
};

INSTANTIATE_TEST_SUITE_P(Presets, GroupRemovalKeepsTest, ::testing::Values(GroupPreset::Open, GroupPreset::Managed),
                         [](const auto& info) { return GroupPresetToString(info.param); });

TEST_F(GroupRemovalKeepsTest, ARemovalKeepsTheChangesThatCount) {
  Hold(GroupPreset::Open);
  const GroupChange add = carol.Add(frank.Id());
  const GroupChange lost = carol.Rename("Walkers", 2);
  const GroupChange won = carol.Rename("Climbers", 3);
  const GroupChange link = carol.LinkAdd("L1");
  for (const GroupChange& c : {add, lost, won, link}) {
    Take(c);
  }
  const GroupChange removal = Removes(bob, carol);
  EXPECT_EQ(removal.keeps, Sorted({grc::Id(add), grc::Id(lost), grc::Id(won), grc::Id(link)}));
  const GroupRosterView view = Take(removal);
  EXPECT_FALSE(view.Lists(carol.Id()));
  EXPECT_TRUE(view.Lists(frank.Id())) << "who the member brought in stays";
  EXPECT_EQ(view.title, "Climbers");
}

TEST_F(GroupRemovalKeepsTest, InAManagedGroupAMembersRenameAddAndLinkAreNotKept) {
  Hold(GroupPreset::Managed);
  for (const GroupChange& c : {carol.Rename("Climbers", 2), carol.Add(frank.Id()), carol.LinkAdd("L1")}) {
    Take(c);
  }
  const GroupChange removal = Removes(bob, carol);
  EXPECT_TRUE(removal.keeps.empty());
  const GroupRosterView view = Take(removal);
  EXPECT_FALSE(view.Lists(carol.Id()));
  EXPECT_FALSE(view.Lists(frank.Id()));
  EXPECT_EQ(view.title, "Hikers");
}

TEST_P(GroupRemovalKeepsTest, AMembersRemovalIsNotKeptNorWhatItKeeps) {
  Hold(GetParam());
  const GroupChange add = erin.Add(frank.Id());
  const GroupChange of_admin = carol.Remove(dave.Id());
  const GroupChange of_member = carol.Remove(erin.Id(), {}, {grc::Id(add)});
  Take(add);
  Take(of_admin);
  const GroupRosterView before = Take(of_member);
  const GroupChange removal = Removes(bob, carol);
  EXPECT_TRUE(removal.keeps.empty());
  const GroupRosterView view = Take(removal);
  EXPECT_FALSE(view.Lists(carol.Id()));
  EXPECT_TRUE(view.Lists(dave.Id()));
  EXPECT_TRUE(view.Lists(erin.Id()));
  EXPECT_EQ(view.Lists(frank.Id()), before.Lists(frank.Id())) << "as it was before the removal";
}

TEST_P(GroupRemovalKeepsTest, AnAdminsRemovalIsKeptWhenTheAdminIsRemoved) {
  Hold(GetParam());
  const GroupChange of_member = bob.Remove(erin.Id());
  Take(of_member);
  const GroupChange removal = Removes(alice, bob);
  EXPECT_EQ(removal.keeps, Ids{grc::Id(of_member)});
  const GroupRosterView view = Take(removal);
  EXPECT_FALSE(view.Lists(bob.Id()));
  EXPECT_FALSE(view.Lists(erin.Id())) << "still removed";
}

TEST_F(GroupRemovalKeepsTest, AChangeNotProvedHereIsNotKept) {
  Hold(GroupPreset::Open);
  book.cards.erase(carol.Id());
  const GroupChange add = carol.Add(frank.Id());
  EXPECT_EQ(Take(add).Verdict(grc::Id(add))->reason, GroupChangeReason::NoCard);
  EXPECT_TRUE(Removes(bob, carol).keeps.empty());
  book.Hold(carol.Card()); // the card comes first: the add counts, and is kept
  EXPECT_EQ(Removes(bob, carol).keeps, Ids{grc::Id(add)});
}

TEST_F(GroupRemovalKeepsTest, AnAddItsMembersLeaveUndidIsKeptForWhoThatMemberBroughtIn) {
  Hold(GroupPreset::Open);
  Person& gina = Named("gina");
  book.Hold(gina.Card());
  const GroupChange add_frank = carol.Add(frank.Id());
  const GroupChange add_gina = frank.Add(gina.Id());
  Take(add_frank);
  Take(add_gina);
  EXPECT_TRUE(Take(frank.Leave({grc::Id(add_frank)}, {grc::Id(add_gina)})).Lists(gina.Id()));
  const GroupChange removal = Removes(bob, carol);
  EXPECT_EQ(removal.keeps, Ids{grc::Id(add_frank)});
  EXPECT_TRUE(Take(removal).Lists(gina.Id()));
}

TEST_F(GroupRemovalKeepsTest, ALeaveKeepsTheLeaversChangesThatCount) {
  Hold(GroupPreset::Open);
  const GroupChange add = carol.Add(frank.Id());
  const GroupChange off_card = carol.Rename("Climbers", 2, "2"); // a device the card does not list any more
  book.Hold(carol.Card({"1", "2"}, 1000));
  Take(add);
  Take(off_card);
  book.Hold(carol.Card({"1"}, 2000));
  auto draft = grs::DraftLeave(*roster, kGroupId, carol.Id(), carol.Device().peer_id, book.Lookup(), kNowMs);
  ASSERT_TRUE(draft) << draft.error().message;
  EXPECT_EQ(draft->keeps, Ids{grc::Id(add)});
  const GroupRosterView view = Take(carol.Signed(*draft));
  EXPECT_TRUE(view.Lists(frank.Id()));
  EXPECT_EQ(view.title, "Hikers");
}

/** `who`'s removal of `member` as an app that keeps whatever the member signed would make it. */
GroupChange RemovesKeeping(const Person& who, const Person& member, const std::vector<GroupChange>& kept) {
  Ids ids;
  for (const GroupChange& c : kept) {
    ids.push_back(grc::Id(c));
  }
  std::sort(ids.begin(), ids.end());
  return who.Remove(member.Id(), {}, ids);
}

TEST_F(GroupRemovalKeepsTest, AKeptChangeStillNeedsItsSignersRight) {
  Hold(GroupPreset::Managed);
  const std::vector<GroupChange> changes = {carol.Rename("Climbers", 2), carol.Add(frank.Id()), carol.LinkAdd("L1"),
                                            carol.Remove(dave.Id())};
  const GroupChange removal = RemovesKeeping(bob, carol, changes);
  Take(removal);
  for (const GroupChange& c : changes) {
    EXPECT_EQ(Take(c).Verdict(grc::Id(c))->reason, GroupChangeReason::NotAllowed);
  }
  const GroupRosterView view = Take(removal);
  EXPECT_FALSE(view.Lists(carol.Id()));
  EXPECT_FALSE(view.Lists(frank.Id()));
  EXPECT_TRUE(view.Lists(dave.Id()));
  EXPECT_TRUE(view.links.empty());
  EXPECT_EQ(view.title, "Hikers");
}

TEST_P(GroupRemovalKeepsTest, AMembersKeptRemovalOfAnAdminDoesNotCountNorWhatItKeeps) {
  Hold(GetParam());
  const GroupChange rename = dave.Rename("Climbers", 2, "2"); // a device off Dave's card: only a keep lets it count
  const GroupChange of_admin = RemovesKeeping(carol, dave, {rename});
  for (const GroupChange& c : {rename, of_admin}) {
    Take(c);
  }
  const GroupRosterView view = Take(RemovesKeeping(bob, carol, {of_admin}));
  EXPECT_TRUE(view.Lists(dave.Id()));
  EXPECT_EQ(view.title, "Hikers");
}

TEST_P(GroupRemovalKeepsTest, AnAdminsKeptChangesCountUntilAStatementTakesTheRight) {
  Hold(GetParam());
  const GroupChange of_erin = bob.Remove(erin.Id());
  Take(of_erin);
  EXPECT_FALSE(Take(RemovesKeeping(alice, bob, {of_erin})).Lists(erin.Id()));

  GroupRosterStatement next = *grs::Held(roster->LoadMetadata(kGroupId).value().value());
  next.roster_epoch += 1;
  for (GroupRosterStatementMember& m : next.members) {
    m.role = m.identity == bob.Id() ? MemberRole::Member : m.role;
  }
  ASSERT_TRUE(*grs::KeepAndCatchUp(*roster, test::SignedStatement(alice, next), book.Lookup(), kNowMs));
  const auto view = grs::CurrentView(*roster, kGroupId, book.Lookup(), kNowMs);
  EXPECT_TRUE(view->Lists(erin.Id())) << "judged by the latest statement, as every change";
  EXPECT_FALSE(view->Lists(bob.Id()));
}

} // namespace
} // namespace pp::conversation
