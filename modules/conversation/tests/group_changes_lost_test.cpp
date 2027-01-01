// A change made on this device that a statement settles and the group does not show: which ones they are (ChangesLost),
// that each is told once (KeepStatement's `settled`), and the line's detail.
#include "conversation/GroupChangesLost.h"
#include "conversation/GroupChangeLines.h"
#include "conversation/GroupMembershipCodec.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/tests/GroupChangeTestKit.h"

#include "common/ValueJson.h"

#include <gtest/gtest.h>

#include <functional>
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
constexpr int64_t kMost = std::numeric_limits<int64_t>::max();
using Lost = GroupMembershipCodec::LostChange;

/** Carol's device, in the group of Alice (owner), Bob (admin), Carol and Dave (members). */
class GroupChangesLostTest : public ::testing::Test {
protected:
  void SetUp() override {
    for (Person* p : {&alice, &bob, &carol, &dave, &erin}) {
      book.Hold(p->Card());
    }
    ASSERT_TRUE(store.ListThreads());
    GroupMetadata metadata;
    metadata.group_id = kGroupId;
    metadata.owner_identity = alice.Id();
    metadata.roster_epoch = 5;
    ASSERT_TRUE(roster.UpsertMetadata(metadata));
    EXPECT_TRUE(Takes(Statement(5)).empty());
  }

  /** Alice's statement at `epoch` (the floor at it: every change made before it is settled), with `edit`. */
  GroupRosterStatement Statement(const uint64_t epoch, const std::function<void(GroupRosterStatement&)>& edit = {}) {
    GroupRosterStatement draft;
    draft.roster_epoch = epoch;
    draft.change_floor_epoch = epoch;
    draft.members = {Row(alice.Id(), MemberRole::Owner), Row(bob.Id(), MemberRole::Admin), Row(carol.Id()),
                     Row(dave.Id())};
    draft.title = "Hikers";
    draft.title_version = 1;
    if (edit) {
      edit(draft);
    }
    return test::SignedStatement(alice, draft);
  }

  void Holds(const GroupChange& change) {
    ASSERT_TRUE(grs::HoldChange(roster, change, book.Lookup(), kNowMs, true));
    ASSERT_TRUE(grs::ApplyView(roster, kGroupId, book.Lookup(), kNowMs));
  }

  /** What the statement, taken in, shows to be lost. */
  std::vector<GroupChange> Takes(const GroupRosterStatement& statement) {
    grs::GroupViewApplied applied;
    const auto kept = grs::KeepAndCatchUp(roster, statement, book.Lookup(), kNowMs, &applied);
    EXPECT_TRUE(kept && *kept);
    return applied.lost;
  }

  /** Bob's removal of `member`, made against the statement of `base` and naming the adds of theirs he saw. */
  GroupChange Removes(const std::string& member, const uint64_t base, std::vector<std::string> adds = {}) const {
    GroupChange change = bob.Draft(GroupChangeKind::Remove);
    change.base_epoch = base;
    change.member = member;
    change.adds = std::move(adds);
    return bob.Signed(std::move(change));
  }

  static std::vector<GroupChangeKind> Kinds(const std::vector<GroupChange>& changes) {
    std::vector<GroupChangeKind> kinds;
    for (const GroupChange& change : changes) {
      kinds.push_back(change.kind);
    }
    return kinds;
  }

  Person& alice = Named("alice");
  Person& bob = Named("bob");
  Person& carol = Named("carol");
  Person& dave = Named("dave");
  Person& erin = Named("erin");
  test::CardBook book;
  InMemoryConversationStore store;
  InMemoryGroupRosterStore roster{store};
};

using Kind = GroupChangeKind;

TEST_F(GroupChangesLostTest, AnAddTheOwnerNeverHadIsLostOnce) {
  const GroupChange add = carol.Add(erin.Id());
  Holds(add);
  EXPECT_EQ(Kinds(Takes(Statement(6))), std::vector<Kind>{Kind::Add});
  EXPECT_TRUE(roster.ListGroupChanges(kGroupId).value().empty());

  EXPECT_TRUE(Takes(Statement(7)).empty()) << "told once";
  ASSERT_TRUE(grs::HoldChange(roster, add, book.Lookup(), kNowMs, true)); // a member hands it back
  EXPECT_TRUE(Takes(Statement(8)).empty()) << "it was settled before";
}

TEST_F(GroupChangesLostTest, WhatTheStatementTookInIsNotLost) {
  const GroupChange add = carol.Add(erin.Id());
  const GroupChange rename = carol.Rename("Walkers", 2);
  const GroupChange link = carol.LinkAdd("link-1");
  for (const GroupChange& change : {add, rename, link}) {
    Holds(change);
  }
  EXPECT_TRUE(
      Takes(Statement(6, [&](GroupRosterStatement& s) {
        s.members.push_back(Row(erin.Id(), MemberRole::Member, carol.Id()));
        s.title = "Walkers";
        s.title_version = 2;
        s.links = {
            {.link_id = "link-1", .secret_hash = link.secret_hash, .maker = carol.Id(), .expires_at = link.expires_at}};
      })).empty());
}

TEST_F(GroupChangesLostTest, NoneIsLostBeforeAStatementSettlesIt) {
  Holds(carol.Add(erin.Id()));
  EXPECT_TRUE(Takes(Statement(6, [](GroupRosterStatement& s) { s.change_floor_epoch = 5; })).empty())
      << "made against the statement before: it still counts";
  EXPECT_EQ(roster.ListGroupChanges(kGroupId).value().size(), 1u);
  EXPECT_EQ(Kinds(Takes(Statement(7))), std::vector<Kind>{Kind::Add});
}

TEST_F(GroupChangesLostTest, OneThatDoesNotCountHereIsNotLostWhileItIsHeld) {
  for (const char* link : {"link-1", "link-2", "link-3"}) { // one more than an account may have
    Holds(carol.LinkAdd(link));
  }
  EXPECT_TRUE(Takes(Statement(6, [](GroupRosterStatement& s) { s.change_floor_epoch = 5; })).empty());
  EXPECT_EQ(roster.ListGroupChanges(kGroupId).value().size(), 3u) << "the owner may still take it in";
}

TEST_F(GroupChangesLostTest, OneNamedAsFoldedThatDidNotCountIsLost) {
  const GroupChange add = carol.Add(erin.Id());
  Holds(add);
  EXPECT_EQ(Kinds(Takes(Statement(6,
                                  [&](GroupRosterStatement& s) {
                                    s.change_floor_epoch = 5;
                                    s.folded = {{.id = group_change::Id(add), .base_epoch = 5}};
                                  }))),
            std::vector<Kind>{Kind::Add});
}

TEST_F(GroupChangesLostTest, AnAddOfSomeoneWhoLeftOrWasRemovedSinceIsNotLost) {
  const GroupChange add = carol.Add(erin.Id());
  Holds(add);
  Holds(erin.Leave({group_change::Id(add)}));
  EXPECT_TRUE(Takes(Statement(6)).empty()) << "they left";

  GroupChange again = carol.Draft(Kind::Add);
  again.base_epoch = 6;
  again.member = erin.Id();
  again.invite_nonce = "invite-2";
  Holds(carol.Signed(again));
  EXPECT_TRUE(Takes(Statement(7,
                              [&](GroupRosterStatement& s) {
                                s.removed = {{.identity = erin.Id(), .removal = "removal-1", .removed_by = bob.Id()}};
                              }))
                  .empty())
      << "they were removed";
}

TEST_F(GroupChangesLostTest, AReAdmitIsLostWhileTheRemovalItLiftsStands) {
  const auto removed = [&](const std::string& removal) {
    return [&, removal](GroupRosterStatement& s) {
      s.removed = {{.identity = erin.Id(), .removal = removal, .removed_by = alice.Id()}};
    };
  };
  EXPECT_TRUE(Takes(Statement(6, removed("removal-1"))).empty());
  const auto readmit = [&](const uint64_t base) {
    GroupChange change = bob.Draft(Kind::Add);
    change.base_epoch = base;
    change.member = erin.Id();
    change.invite_nonce = "invite-1";
    change.readmits = "removal-1";
    return bob.Signed(change);
  };
  Holds(readmit(6));
  EXPECT_EQ(Kinds(Takes(Statement(7, removed("removal-1")))), std::vector<Kind>{Kind::Add});
  Holds(readmit(7));
  EXPECT_TRUE(Takes(Statement(8, removed("removal-2"))).empty()) << "removed again since";
}

// Who came in when is told by the row itself (when and by whom, as one name), never by two people's clocks.
TEST_F(GroupChangesLostTest, ARemovalIsLostWhileItsMemberIsInFromBefore) {
  uint64_t epoch = 5;
  for (const int64_t joined_at : {int64_t{0}, int64_t{1000}, kNowMs - 1000, kNowMs + 86'400'000, kMost}) {
    SCOPED_TRACE(joined_at);
    const auto in = [&](GroupRosterStatement& s) { s.members.back().joined_at = joined_at; };
    EXPECT_TRUE(Takes(Statement(++epoch, in)).empty());
    Holds(Removes(dave.Id(), epoch));
    EXPECT_EQ(Kinds(Takes(Statement(++epoch, in))), std::vector<Kind>{Kind::Remove});
  }
}

TEST_F(GroupChangesLostTest, ARemovalIsNotLostOnceItsMemberCameInAgain) {
  uint64_t epoch = 5;
  for (const int64_t joined_at : {int64_t{0}, int64_t{1001}, kNowMs - 1000, kNowMs, kMost}) {
    SCOPED_TRACE(joined_at);
    EXPECT_TRUE(Takes(Statement(++epoch)).empty());
    Holds(Removes(dave.Id(), epoch));
    EXPECT_TRUE(
        Takes(Statement(++epoch, [&](GroupRosterStatement& s) { s.members.back().joined_at = joined_at; })).empty());
  }
  EXPECT_TRUE(Takes(Statement(++epoch)).empty());
  Holds(Removes(dave.Id(), epoch));
  EXPECT_TRUE(
      Takes(Statement(++epoch, [&](GroupRosterStatement& s) { s.members.back().added_by = carol.Id(); })).empty())
      << "the same time by someone else";

  const auto carol_at_7 = [](GroupRosterStatement& s) { s.members[2].joined_at = 7; };
  EXPECT_TRUE(Takes(Statement(++epoch, carol_at_7)).empty());
  Holds(Removes(dave.Id(), epoch));
  EXPECT_TRUE(Takes(Statement(++epoch,
                              [&](GroupRosterStatement& s) {
                                carol_at_7(s);
                                s.members.back().joined_at = 7;
                              }))
                  .empty())
      << "as another member's row reads";
}

TEST_F(GroupChangesLostTest, ARemovalIsLostWhileItsMemberIsInByAnAddItNames) {
  uint64_t epoch = 5;
  for (const int64_t at : {int64_t{1}, kNowMs - 1000, kNowMs + 86'400'000}) {
    SCOPED_TRACE(at);
    EXPECT_TRUE(Takes(Statement(++epoch)).empty());
    GroupChange add = carol.Draft(Kind::Add);
    add.base_epoch = epoch;
    add.member = erin.Id();
    add.invite_nonce = "invite-1";
    add.at = at;
    add = carol.Signed(add);
    Holds(add);
    Holds(Removes(erin.Id(), epoch, {group_change::Id(add)}));
    const auto in = [&](GroupRosterStatement& s) {
      s.members.push_back(Row(erin.Id(), MemberRole::Member, carol.Id()));
      s.members.back().joined_at = at;
    };
    EXPECT_EQ(Kinds(Takes(Statement(++epoch, in))), std::vector<Kind>{Kind::Remove});

    EXPECT_TRUE(Takes(Statement(++epoch)).empty());
    add.base_epoch = epoch;
    Holds(carol.Signed(add));
    Holds(Removes(erin.Id(), epoch, {"another-add"}));
    EXPECT_TRUE(Takes(Statement(++epoch, in)).empty()) << "by an add it had not seen";
  }
}

TEST_F(GroupChangesLostTest, ARemovalIsLostWhileTheAddItNamesStillCounts) {
  const GroupChange add = carol.Add(erin.Id());
  Holds(add);
  const GroupChange named = Removes(erin.Id(), 5, {group_change::Id(add)});
  const GroupChange unseen = Removes(erin.Id(), 5, {"another-add"});
  Holds(named);
  Holds(unseen);
  const auto lost = Takes(Statement(6, [&](GroupRosterStatement& s) {
    s.change_floor_epoch = 5;
    s.folded = {{.id = group_change::Id(named), .base_epoch = 5}, {.id = group_change::Id(unseen), .base_epoch = 5}};
  }));
  ASSERT_EQ(lost.size(), 1u);
  EXPECT_EQ(group_change::Id(lost[0]), group_change::Id(named));
}

TEST_F(GroupChangesLostTest, ARenameIsLostToAnOlderTitleAlone) {
  Holds(carol.Rename("Walkers", 3));
  EXPECT_EQ(Kinds(Takes(Statement(6))), std::vector<Kind>{Kind::Rename});

  GroupChange again = carol.Draft(Kind::Rename);
  again.base_epoch = 6;
  again.title = "Walkers";
  again.title_version = 3;
  Holds(carol.Signed(again));
  EXPECT_TRUE(Takes(Statement(7,
                              [](GroupRosterStatement& s) {
                                s.title = "Climbers";
                                s.title_version = 4;
                              }))
                  .empty())
      << "someone renamed it after";
}

TEST_F(GroupChangesLostTest, APictureChangeIsNeverAmongThem) {
  Holds(carol.SetsPicture(test::PictureAt(1), "Walkers", 3));
  EXPECT_TRUE(Takes(Statement(6)).empty()) << "a device keeps it until a statement carries it";
}

TEST_F(GroupChangesLostTest, LinksByWhetherTheyWork) {
  Holds(carol.LinkAdd("link-1"));
  Holds(carol.LinkAdd("link-2", kNowMs + 1000));
  Holds(carol.LinkRevoke("link-2"));
  EXPECT_EQ(Kinds(Takes(Statement(6))), std::vector<Kind>{Kind::LinkAdd}) << "the other one was taken back";

  const GroupInviteLink works{
      .link_id = "link-3", .secret_hash = "hash", .maker = carol.Id(), .expires_at = kNowMs + 86'400'000};
  EXPECT_TRUE(Takes(Statement(7, [&](GroupRosterStatement& s) { s.links = {works}; })).empty());
  GroupChange revoke = carol.Draft(Kind::LinkRevoke);
  revoke.base_epoch = 7;
  revoke.link_id = "link-3";
  Holds(carol.Signed(revoke));
  EXPECT_EQ(Kinds(Takes(Statement(8, [&](GroupRosterStatement& s) { s.links = {works}; }))),
            std::vector<Kind>{Kind::LinkRevoke});
}

TEST_F(GroupChangesLostTest, ALinkPastItsTimeIsNotLost) {
  GroupChange link = carol.LinkAdd("link-1", kNowMs);
  const GroupRosterView view = ComputeRoster(Statement(6), {}, book.Lookup(), kNowMs);
  const std::string title = "Hikers";
  EXPECT_TRUE(ChangesLost({.changes = {link}}, {.view = view, .title = title, .title_version = 1}, kNowMs).empty());
  link.expires_at = kNowMs + 1;
  EXPECT_EQ(ChangesLost({.changes = {link}}, {.view = view, .title = title, .title_version = 1}, kNowMs).size(), 1u);
}

// A link that states more than a week is over a week after its change came: its loss is told until then.
TEST_F(GroupChangesLostTest, ALinkHeldToItsLongestLifeIsNotLostAfterIt) {
  constexpr int64_t kLast = kNowMs + 7 * 86'400'000LL + 300'000;
  const GroupChange over = carol.LinkAdd("link-1", std::numeric_limits<int64_t>::max());
  const GroupChange runs = carol.LinkAdd("link-2", std::numeric_limits<int64_t>::max());
  ASSERT_TRUE(grs::HoldChange(roster, over, book.Lookup(), kNowMs, true));
  ASSERT_TRUE(grs::HoldChange(roster, runs, book.Lookup(), kNowMs + 1, true));
  ASSERT_TRUE(grs::ApplyView(roster, kGroupId, book.Lookup(), kNowMs + 1));
  grs::GroupViewApplied applied;
  ASSERT_TRUE(grs::KeepAndCatchUp(roster, Statement(6), book.Lookup(), kLast, &applied));
  ASSERT_EQ(applied.lost.size(), 1u);
  EXPECT_EQ(applied.lost[0].link_id, "link-2");
}

TEST_F(GroupChangesLostTest, SomeoneWhoIsOutLosesNothing) {
  Holds(carol.Add(erin.Id()));
  EXPECT_TRUE(Takes(Statement(6, [&](GroupRosterStatement& s) { s.members.erase(s.members.begin() + 2); })).empty());
}

TEST_F(GroupChangesLostTest, TheOldestComesFirstAndAReplyBringsThemToo) {
  // By when each was first held here, whatever time its signer wrote.
  GroupChange last = bob.Draft(Kind::LinkAdd);
  last.link_id = "link-1";
  last.secret_hash = "hash-link-1";
  last.expires_at = kNowMs + 86'400'000;
  last.at = 1;
  GroupChange first = carol.Draft(Kind::Rename);
  first.title = "Walkers";
  first.title_version = 3;
  first.at = kNowMs + 86'400'000;
  ASSERT_TRUE(grs::HoldChange(roster, bob.Signed(last), book.Lookup(), kNowMs, true));
  ASSERT_TRUE(grs::HoldChange(roster, carol.Add(erin.Id()), book.Lookup(), kNowMs - 1, true));
  ASSERT_TRUE(grs::HoldChange(roster, carol.Signed(first), book.Lookup(), kNowMs - 2, true));
  ASSERT_TRUE(grs::ApplyView(roster, kGroupId, book.Lookup(), kNowMs));
  auto request = grs::BeginCatchUp(roster, kGroupId, kNowMs);
  ASSERT_TRUE(request && *request);
  grs::GroupViewApplied applied;
  const auto outcome =
      grs::ApplyReply(roster, {.group_id = kGroupId, .request_id = (*request)->request_id, .statement = Statement(6)},
                      carol.Id(), bob.Id(), book.Lookup(), kNowMs, nullptr, &applied);
  ASSERT_TRUE(outcome);
  EXPECT_EQ(*outcome, grs::ReplyOutcome::Active);
  EXPECT_EQ(Kinds(applied.lost), (std::vector<Kind>{Kind::Rename, Kind::Add, Kind::LinkAdd}));
}

TEST_F(GroupChangesLostTest, TheLineSaysThisDevicesOwnAndNoOthers) {
  const auto thread = store.FindOrCreateGroupThread(kGroupId, "Hikers", {});
  ASSERT_TRUE(thread);
  const std::vector<GroupChange> lost = {
      carol.Add(erin.Id()),       carol.Add(erin.Id(), "invite-2", "", "2"), dave.Rename("Climbers", 2),
      carol.Rename("Walkers", 2), carol.AddByLink(erin.Id(), "link-1"),      carol.LinkAdd("link-1"),
      carol.LinkRevoke("link-2")};
  const std::string device = carol.Device().peer_id;
  ASSERT_TRUE(group_change_lines::AppendLost(store, kGroupId, lost, carol.Id(), device));
  GroupChange another = dave.Rename("Climbers", 2);
  another.signer_device = device;
  ASSERT_TRUE(group_change_lines::AppendLost(store, kGroupId, {another}, carol.Id(), device));
  const auto rows = store.GetMessages(thread->id).value();
  ASSERT_EQ(rows.size(), 1u) << "and no empty line";
  EXPECT_EQ(rows.front().text, "Some of your changes aren't in the group");
  const auto said = GroupMembershipCodec::DecodeGroupChangesLostFromMessage(rows.front());
  ASSERT_TRUE(said) << said.error().message;
  EXPECT_EQ(said->group_id, kGroupId);
  EXPECT_EQ(said->lost, (std::vector<Lost>{{.kind = Lost::Kind::Add, .member = erin.Id()},
                                           {.kind = Lost::Kind::Rename, .title = "Walkers"},
                                           {.kind = Lost::Kind::Add, .member = erin.Id(), .by_link = true},
                                           {.kind = Lost::Kind::LinkAdd, .link_id = "link-1"},
                                           {.kind = Lost::Kind::LinkRevoke, .link_id = "link-2"}}));
}

TEST(GroupChangesLostCodecTest, AKindThisBuildDoesNotKnowIsPassedOn) {
  const auto line = GroupMembershipCodec::BuildSystemMessage(
      "thread", GroupMembershipControlType::GroupChangesLost, "x",
      R"({"group_id":"group:g1","lost":[{"kind":"leave"},{"kind":"remove","member":"account:a"},7]})", "account:me");
  ASSERT_TRUE(line);
  const auto said = GroupMembershipCodec::DecodeGroupChangesLostFromMessage(*line);
  ASSERT_TRUE(said);
  EXPECT_EQ(said->lost,
            (std::vector<Lost>{{.kind = Lost::Kind::Other}, {.kind = Lost::Kind::Remove, .member = "account:a"}}));
  const auto other = GroupMembershipCodec::BuildSystemMessage("thread", GroupMembershipControlType::GroupPictureChanged,
                                                              "x", "{}", "account:me");
  EXPECT_FALSE(GroupMembershipCodec::DecodeGroupChangesLostFromMessage(*other));
}

} // namespace
} // namespace pp::conversation
