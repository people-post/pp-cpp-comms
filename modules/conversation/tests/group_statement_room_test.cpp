// The owner's statement at its most: what gives way, in which order, and that every device makes the same of it.
#include "conversation/GroupChangePlaces.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "conversation/tests/GroupDeviceTestKit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using test::Device;
using test::Hikers;
using test::kNowMs;
using test::Person;
namespace grc = group_change;
namespace grs = group_roster_sync;
namespace codec = group_roster_sync_codec;

class GroupStatementRoomTest : public ::testing::Test {
protected:
  static std::string Gone(const size_t n) { return "account:" + std::string(39, 'g') + std::to_string(1000 + n); }

  /** A group at its most of members and links, with `removed` accounts out since long ago. */
  GroupRosterStatement Full(const size_t removed, const uint64_t epoch = 5) {
    GroupRosterStatement s = hikers.Statement(1, "Hikers", epoch);
    while (s.members.size() < kMaxGroupMembers) {
      s.members.push_back(test::Row("account:" + std::string(39, 'm') + std::to_string(1000 + s.members.size()),
                                    MemberRole::Member, bob.Id()));
    }
    for (const GroupRosterStatementMember& m : s.members) {
      for (size_t n = 0; n < kMaxLiveLinks; ++n) {
        s.links.push_back({.link_id = std::string(60, 'b') + std::to_string(1000 + s.links.size()),
                           .secret_hash = std::string(64, 'c'),
                           .maker = m.identity,
                           .expires_at = kNowMs + 1'000'000,
                           .max_uses = 50});
      }
    }
    for (size_t n = 0; n < removed; ++n) {
      s.removed.push_back(
          {.identity = Gone(n), .removal = std::string(60, 'd') + std::to_string(1000 + n), .removed_by = alice.Id()});
    }
    return test::SignedStatement(alice, s);
  }

  /** Bob, an admin, takes in and removes `count` new accounts, all on the statement at `epoch`. */
  std::vector<GroupChange> Burst(const size_t count, const uint64_t epoch, const std::string& tag) {
    std::vector<GroupChange> all;
    for (size_t n = 0; n < count; ++n) {
      GroupChange add = bob.Add("account:" + tag + std::string(36, 'p') + std::to_string(1000 + n));
      add.base_epoch = epoch;
      add = bob.Signed(std::move(add));
      GroupChange out = bob.Remove(add.member, {grc::Id(add)});
      out.base_epoch = epoch;
      all.push_back(add);
      all.push_back(bob.Signed(std::move(out)));
    }
    return all;
  }

  /** `times` handings-over by as many people, or by `people` in turn, the last to Alice. */
  std::vector<GroupOwnerTransfer> HandedOn(const size_t times, size_t people = 0) {
    std::vector<GroupOwnerTransfer> chain;
    people = people == 0 ? times : people;
    while (before_.size() < people) {
      before_.push_back(std::make_unique<Person>("before" + std::to_string(before_.size())));
    }
    for (size_t n = 0; n < times; ++n) {
      Person& from = *before_[n % people];
      const std::string to = n + 1 < times ? before_[(n + 1) % people]->Id() : alice.Id();
      chain.push_back(group_roster_statement::SignTransfer(from, from.Key(), test::kGroupId, to, n + 1).value());
    }
    return chain;
  }
  /** Someone who passes through the group; their card is known. */
  const Person& Passing(const size_t n) {
    while (passing_.size() <= n) {
      passing_.push_back(std::make_unique<Person>("passing" + std::to_string(passing_.size())));
      hikers.book.Hold(passing_.back()->Card());
    }
    return *passing_[n];
  }

  static size_t Bytes(const GroupRosterStatement& statement) { return codec::EncodeStatement(statement).size(); }
  static std::set<std::string> Out(const GroupRosterStatement& statement) {
    std::set<std::string> out;
    for (const GroupRemovedMember& r : statement.removed) {
      out.insert(r.identity);
    }
    return out;
  }

  /** Whom the roster lists, with what role, and whom it has out, by which removal. */
  static std::set<std::string> Says(const Device& device) {
    std::set<std::string> says;
    const GroupRosterView view = device.View();
    for (const GroupRosterViewMember& m : view.members) {
      says.insert("in " + m.identity + " " + std::to_string(static_cast<int>(m.role)));
    }
    for (const GroupRemovedMember& r : view.removed) {
      says.insert("out " + r.identity + " " + r.removal + " " + r.removed_by);
    }
    return says;
  }

  Hikers hikers;
  Person& alice = hikers.alice;
  Person& bob = hikers.bob;
  Person& carol = hikers.carol;

  /** Who handed the group on (HandedOn), in turn. */
  std::vector<std::unique_ptr<Person>> before_;

private:
  std::vector<std::unique_ptr<Person>> passing_;
};

TEST_F(GroupStatementRoomTest, OneThatFitsNamesWhatItFoldsAndLeavesNoOneOut) {
  Device owner(hikers);
  owner.Hears(Full(50));
  owner.Hears(bob.Remove(carol.Id(), {}));
  grs::OwnerDraftLeftOut left_out;
  const GroupRosterStatement next = owner.Folds(&left_out);
  EXPECT_EQ(next.folded.size(), 1u);
  EXPECT_LT(next.change_floor_epoch, next.roster_epoch);
  EXPECT_FALSE(left_out.settled_all);
  EXPECT_EQ(left_out.removed_for_room, 0u);
  EXPECT_EQ(next.removed.size(), 51u);
}

// One admin's burst, as much as a device holds, again and again: each fold settles all of it, and every device agrees.
TEST_F(GroupStatementRoomTest, ABurstIsSettledByOneStatementEachTime) {
  Device owner(hikers), member(hikers), away(hikers);
  const GroupRosterStatement start = Full(60);
  for (Device* d : {&owner, &member, &away}) {
    d->Hears(start);
  }
  uint64_t epoch = start.roster_epoch;
  std::set<std::string> before = Out(start);
  for (const char* tag : {"1st", "2nd", "3rd"}) {
    SCOPED_TRACE(tag);
    const std::vector<GroupChange> burst = Burst(kPlacesForAny - 1, epoch, tag);
    ASSERT_TRUE(grs::HoldCarried(owner.roster, burst, hikers.book.Lookup(), kNowMs));
    ASSERT_TRUE(grs::HoldCarried(member.roster, {burst.rbegin(), burst.rend()}, hikers.book.Lookup(), kNowMs));
    for (Device* d : {&owner, &member}) {
      d->Recompute();
      ASSERT_EQ(d->HeldCount(), burst.size());
    }
    grs::OwnerDraftLeftOut left_out;
    const GroupRosterStatement next = owner.Folds(&left_out);
    epoch = next.roster_epoch;
    EXPECT_LE(Bytes(next), codec::kMaxStatementBytes);
    EXPECT_TRUE(left_out.settled_all);
    EXPECT_TRUE(next.folded.empty());
    EXPECT_EQ(next.change_floor_epoch, next.roster_epoch);
    EXPECT_EQ(next.members.size(), kMaxGroupMembers);
    EXPECT_EQ(next.links.size(), start.links.size());
    const std::set<std::string> out = Out(next);
    const bool older_left =
        std::any_of(out.begin(), out.end(), [&before](const auto& id) { return before.contains(id); });
    const auto added = static_cast<size_t>(
        std::count_if(out.begin(), out.end(), [&before](const auto& id) { return !before.contains(id); }));
    EXPECT_TRUE(!older_left || added == kPlacesForAny - 1) << "none of these goes before all from before are gone";
    before = out;
    for (Device* d : {&member, &away}) {
      d->Hears(next);
    }
    for (Device* d : {&owner, &member, &away}) {
      EXPECT_EQ(d->HeldCount(), 0u);
      ASSERT_TRUE(grs::HoldCarried(d->roster, burst, hikers.book.Lookup(), kNowMs));
      d->Recompute();
      EXPECT_EQ(d->HeldCount(), 0u) << "handed on again";
      EXPECT_EQ(Says(*d), Says(owner));
    }
  }
}

// After one that left accounts out, there is room for removals that are named, and what is on its way still counts.
TEST_F(GroupStatementRoomTest, AfterRowsWentTheNextStatementsNameWhatTheyFold) {
  Device owner(hikers);
  owner.Hears(Full(300));
  owner.Hears(bob.Remove(carol.Id(), {}));
  grs::OwnerDraftLeftOut left_out;
  GroupRosterStatement next = owner.Folds(&left_out);
  EXPECT_GT(left_out.removed_for_room, 0u);
  EXPECT_TRUE(Out(next).contains(carol.Id())) << "removed since";
  for (size_t n = 0; n < 15; ++n) {
    SCOPED_TRACE(n);
    const std::vector<GroupChange> one = Burst(1, next.roster_epoch, std::to_string(n) + "x");
    for (const GroupChange& change : one) {
      owner.Hears(change);
    }
    next = owner.Folds(&left_out);
    EXPECT_FALSE(left_out.settled_all);
    EXPECT_EQ(left_out.removed_for_room, 0u);
    EXPECT_FALSE(next.folded.empty());
    EXPECT_LE(Bytes(next), codec::kMaxStatementBytes);
  }
}

// The most that no floor settles, in a full group that was handed on: names have what links leave them. Those of who is not
// in are not missed. Those of members that find no room are named by the statements after.
TEST_F(GroupStatementRoomTest, WhatHasNoRoomToBeNamedIsNotHeldOrIsNamedByTheStatementsAfter) {
  for (const bool all_find_room : {true, false}) {
    SCOPED_TRACE(all_find_room);
    GroupRosterStatement start = Full(0, 9);
    for (size_t n = 0; !all_find_room && n < grs::kRemovedBeforeLinks; ++n) { // some of the members have cards here
      GroupRosterStatementMember& m = *std::find_if(start.members.begin(), start.members.end(), [](const auto& one) {
        return one.identity.find("mmmm") != std::string::npos;
      });
      for (GroupInviteLink& link : start.links) {
        link.maker = link.maker == m.identity ? Passing(n).Id() : link.maker;
      }
      m.identity = Passing(n).Id();
    }
    start.owner_chain = HandedOn(grs::kMaxHandOversKept);
    start.ext = pp::ExtArea::FromEntries({{.type = 0x0042, .value = std::vector<uint8_t>(4090, 1)}}).value();
    start = test::SignedStatement(alice, start);
    Device owner(hikers), member(hikers), away(hikers);
    for (Device* d : {&owner, &member, &away}) {
      d->Hears(start);
    }
    std::vector<GroupChange> all;
    for (size_t n = 0; n < kPlacesFromLater; ++n) { // by a member: titles, each over the last
      GroupChange title = carol.Rename("T" + std::to_string(n), 2 + n);
      title.base_epoch = 1000;
      all.push_back(carol.Signed(std::move(title)));
    }
    for (size_t n = 0; !all_find_room && n < grs::kRemovedBeforeLinks; ++n) { // of members: each leaves, and is removed
      const Person& who = Passing(n);
      GroupChange leave = who.Leave({});
      leave.base_epoch = 1000;
      all.push_back(who.Signed(std::move(leave)));
      GroupChange out = bob.Remove(who.Id(), {});
      out.base_epoch = 1000;
      all.push_back(bob.Signed(std::move(out)));
    }
    for (size_t n = 0; all_find_room && n < kPlacesForAny - kPlacesFromLater - 1; ++n) { // by who came and left again
      const Person& who = Passing(n);
      GroupChange add = bob.Add(who.Id());
      add.base_epoch = start.roster_epoch;
      all.push_back(bob.Signed(std::move(add)));
      GroupChange leave = who.Leave({grc::Id(all.back())});
      leave.base_epoch = 1000;
      all.push_back(who.Signed(std::move(leave)));
    }
    for (Device* d : {&owner, &member, &away}) {
      ASSERT_TRUE(grs::HoldCarried(d->roster, all, hikers.book.Lookup(), kNowMs));
      d->Recompute();
      ASSERT_GT(d->HeldCount(), all_find_room ? 300u : 100u);
    }
    grs::OwnerDraftLeftOut left_out;
    GroupRosterStatement next = owner.Folds(&left_out);
    EXPECT_LT(next.folded.size(), all.size()) << "not all have a name";
    EXPECT_EQ(left_out.names_for_room > 0, !all_find_room);
    EXPECT_EQ(owner.HeldCount(), left_out.names_for_room);
    size_t statements = 1;
    for (; owner.HeldCount() > 0; ++statements) {
      ASSERT_LT(statements, 8u);
      EXPECT_LE(Bytes(next), codec::kMaxStatementBytes);
      member.Hears(next);
      EXPECT_EQ(Says(member), Says(owner));
      EXPECT_EQ(member.HeldCount(), owner.HeldCount());
      next = owner.Folds(&left_out);
    }
    EXPECT_EQ(statements > 1, !all_find_room);
    EXPECT_LE(Bytes(next), codec::kMaxStatementBytes);
    for (Device* d : {&member, &away}) {
      d->Hears(next);
      EXPECT_EQ(Says(*d), Says(owner));
    }
    EXPECT_EQ(member.HeldCount(), 0u);
    EXPECT_EQ(member.Title(), owner.Title());
    // All of it said again, as by a device that held it all along: who is in and out stays as it is.
    const std::set<std::string> says = Says(owner);
    for (Device* d : {&owner, &member, &away}) {
      ASSERT_TRUE(grs::HoldCarried(d->roster, all, hikers.book.Lookup(), kNowMs));
      d->Recompute();
      EXPECT_EQ(Says(*d), says);
      EXPECT_EQ(d->Title(), "T63") << "a title that found no place before has one now";
    }
  }
}

// Changes by who came and went, each said to be on a later statement, ask for more names than there is room for. They push
// out no one removed: only what is kept free for names does.
TEST_F(GroupStatementRoomTest, NamesPushOutNoOneRemoved) {
  GroupRosterStatement start = Full(170);
  Device owner(hikers);
  owner.Hears(start);
  std::vector<GroupChange> all;
  for (size_t n = 0; n < kPlacesForAny - 1; ++n) {
    const Person& who = Passing(n);
    GroupChange add = bob.Add(who.Id());
    add.base_epoch = start.roster_epoch;
    all.push_back(bob.Signed(std::move(add)));
    GroupChange leave = who.Leave({grc::Id(all.back())});
    leave.base_epoch = 1000;
    all.push_back(who.Signed(std::move(leave)));
  }
  ASSERT_TRUE(grs::HoldCarried(owner.roster, all, hikers.book.Lookup(), kNowMs));
  owner.Recompute();
  ASSERT_GT(owner.HeldCount(), 300u);
  grs::OwnerDraftLeftOut left_out;
  const GroupRosterStatement next = owner.Folds(&left_out);
  EXPECT_LE(left_out.removed_for_room, grs::kFreeForNames / 200);
  EXPECT_FALSE(next.folded.empty());
  EXPECT_LE(Bytes(next), codec::kMaxStatementBytes);
  EXPECT_EQ(owner.HeldCount(), 0u);
}

// Someone removed is still known, by their row: a device goes on holding what they signed, so it has a name before the
// changes of who is not known at all.
TEST_F(GroupStatementRoomTest, WhatSomeoneRemovedSignedIsNamedAsAMembersIs) {
  GroupRosterStatement start = Full(170);
  Device owner(hikers), member(hikers);
  std::vector<GroupChange> all;
  for (size_t n = 0; n < kPlacesFromLater; ++n) {
    GroupChange title = carol.Rename("T" + std::to_string(n), 2 + n);
    title.base_epoch = 1000;
    all.push_back(carol.Signed(std::move(title)));
  }
  GroupChange out = bob.Remove(carol.Id(), {});
  out.base_epoch = start.roster_epoch;
  all.push_back(bob.Signed(std::move(out)));
  for (size_t n = 0; n < 150; ++n) {
    const Person& who = Passing(n);
    GroupChange add = bob.Add(who.Id());
    add.base_epoch = start.roster_epoch;
    all.push_back(bob.Signed(std::move(add)));
    GroupChange leave = who.Leave({grc::Id(all.back())});
    leave.base_epoch = 1000;
    all.push_back(who.Signed(std::move(leave)));
  }
  for (Device* d : {&owner, &member}) {
    d->Hears(start);
    ASSERT_TRUE(grs::HoldCarried(d->roster, all, hikers.book.Lookup(), kNowMs));
    d->Recompute();
  }
  grs::OwnerDraftLeftOut left_out;
  const GroupRosterStatement next = owner.Folds(&left_out);
  member.Hears(next);
  ASSERT_TRUE(Out(next).contains(carol.Id()));
  EXPECT_EQ(owner.HeldCount(), left_out.names_for_room) << "what is still held has a statement to follow";
  EXPECT_EQ(owner.HeldCount(), 0u) << "there is room for a member's most";
  EXPECT_EQ(member.HeldCount(), 0u);
}

// Two devices of the owner's, that heard the same in another order, leave out the same: of those listed before, the ones
// whose removals' ids are the lowest, and none of those removed since.
TEST_F(GroupStatementRoomTest, EveryDeviceOfTheOwnersLeavesOutTheSameOfTheOlderOnes) {
  const GroupRosterStatement start = Full(300);
  const std::vector<GroupChange> burst = Burst(40, start.roster_epoch, "new");
  Device one(hikers), other(hikers);
  one.Hears(start);
  other.Hears(start);
  ASSERT_TRUE(grs::HoldCarried(one.roster, burst, hikers.book.Lookup(), kNowMs));
  ASSERT_TRUE(grs::HoldCarried(other.roster, {burst.rbegin(), burst.rend()}, hikers.book.Lookup(), kNowMs));
  grs::OwnerDraftLeftOut left_out;
  const GroupRosterStatement next = one.Folds(&left_out);
  EXPECT_EQ(Out(other.Folds()), Out(next));
  ASSERT_GT(left_out.removed_for_room, 0u);
  ASSERT_LT(left_out.removed_for_room, 300u);
  std::set<std::string> rest;
  for (size_t n = left_out.removed_for_room; n < 300; ++n) {
    rest.insert(Gone(n)); // their removals' ids rise with n
  }
  for (size_t n = 0; n < burst.size(); n += 2) {
    rest.insert(burst[n].member);
  }
  EXPECT_EQ(Out(next), rest);
}

// A group at its most of everything, handed on as often as it can be (G027): it fits, with the last removed kept. Links
// give way for that: nobody's only one before another's second, and of a maker's two the one that expires first.
TEST_F(GroupStatementRoomTest, AFullGroupHandedOnSixTimesFitsAndLinksGiveWayInTheirOrder) {
  GroupRosterStatement start = Full(100, 9);
  start.title = std::string(group_change::kMaxTitleBytes, 't');
  start.ext = pp::ExtArea::FromEntries({{.type = 0x0042, .value = std::vector<uint8_t>(4090, 1)}}).value();
  start.owner_chain = HandedOn(grs::kMaxHandOversKept);
  for (size_t n = 0; n < start.links.size(); ++n) {
    start.links[n].expires_at += static_cast<int64_t>(start.links.size() - n); // a maker's two one after the other
  }
  start = test::SignedStatement(alice, start);
  Device owner(hikers), member(hikers);
  owner.Hears(start);
  member.Hears(start);
  owner.Hears(bob.Remove(carol.Id(), {}));
  grs::OwnerDraftLeftOut left_out;
  const GroupRosterStatement next = owner.Folds(&left_out);
  EXPECT_LE(Bytes(next), codec::kMaxStatementBytes);
  EXPECT_TRUE(grs::Fits(next, grs::kFreeForNames - 200));
  EXPECT_EQ(next.owner_chain.size(), grs::kMaxHandOversKept);
  EXPECT_EQ(next.members.size(), kMaxGroupMembers - 1);
  EXPECT_EQ(next.removed.size(), grs::kRemovedBeforeLinks);
  EXPECT_TRUE(Out(next).contains(carol.Id())) << "the last one removed";
  EXPECT_GT(left_out.links_for_room, 0u);
  EXPECT_GE(next.links.size(), 15u) << "some are left";
  std::map<std::string, int64_t> kept;
  std::map<std::string, size_t> of;
  for (const GroupInviteLink& link : next.links) {
    kept[link.maker] = link.expires_at;
    ++of[link.maker];
  }
  EXPECT_TRUE(std::all_of(of.begin(), of.end(), [](const auto& one) { return one.second == 1; }))
      << "no one has two while someone lost their only one";
  for (const GroupInviteLink& link : start.links) {
    if (kept.contains(link.maker)) {
      EXPECT_LE(link.expires_at, kept.at(link.maker));
    }
  }
  member.Hears(next);
  EXPECT_EQ(Says(member), Says(owner));
  EXPECT_EQ(member.View().links.size(), next.links.size());
  EXPECT_FALSE(owner.HoldsFoldable()) << "and no statement after another for it";
}

// An owner who had the group before, by a statement of an app that kept every hand-over: the next carries what it needs (G027),
// and whoever knew any of the owners takes it.
TEST_F(GroupStatementRoomTest, TheNextStatementCarriesOnlyTheHandOversItNeeds) {
  GroupRosterStatement start = Full(0, 9);
  start.owner_chain = HandedOn(3);
  start.owner_chain.insert(start.owner_chain.begin(),
                           group_roster_statement::SignTransfer(alice, alice.Key(), test::kGroupId,
                                                                start.owner_chain.front().from_identity, 1)
                               .value());
  for (size_t n = 1; n < start.owner_chain.size(); ++n) { // each an epoch later than HandedOn has it
    GroupOwnerTransfer& t = start.owner_chain[n];
    t = group_roster_statement::SignTransfer(*before_[n - 1], before_[n - 1]->Key(), test::kGroupId, t.to_identity,
                                             n + 1)
            .value();
  }
  Device owner(hikers);
  owner.Hears(test::SignedStatement(alice, start));
  owner.Hears(bob.Rename("Walkers", 2));
  const GroupRosterStatement next = owner.Folds();
  ASSERT_EQ(next.owner_chain.size(), 3u);
  EXPECT_EQ(next.owner_chain.front().from_identity, before_[0]->Id());
  EXPECT_TRUE(group_roster_statement::Verify(next, alice.Id()));
  for (const auto& past : before_) {
    EXPECT_TRUE(group_roster_statement::Verify(next, past->Id()));
  }
}

TEST_F(GroupStatementRoomTest, UpToThreeHandOversEveryLinkOfAFullGroupFits) {
  GroupRosterStatement start = Full(0);
  start.title = std::string(group_change::kMaxTitleBytes, 't');
  start.ext = pp::ExtArea::FromEntries({{.type = 0x0042, .value = std::vector<uint8_t>(4090, 1)}}).value();
  start.owner_chain = HandedOn(3);
  Device owner(hikers);
  owner.Hears(test::SignedStatement(alice, start));
  owner.Hears(bob.Rename("Walkers", 2));
  grs::OwnerDraftLeftOut left_out;
  EXPECT_EQ(owner.Folds(&left_out).links.size(), start.links.size());
  EXPECT_EQ(left_out.links_for_room, 0u);
}

// The maker's device says there is no room before it makes a link. An app that does not look makes it all the same: it
// counts until the owner's next statement, which leaves out as many as it takes, and nothing follows by itself.
TEST_F(GroupStatementRoomTest, ALinkWithNoRoomIsRefusedToItsMakerAndLeftOutOfTheStatement) {
  GroupRosterStatement start = Full(0, 9);
  start.ext = pp::ExtArea::FromEntries({{.type = 0x0042, .value = std::vector<uint8_t>(4090, 1)}}).value();
  start.owner_chain = HandedOn(grs::kMaxHandOversKept);
  Device owner(hikers), maker(hikers);
  owner.Hears(test::SignedStatement(alice, start));
  owner.Hears(bob.Rename("Walkers", 2));
  const GroupRosterStatement full = owner.Folds();
  maker.Hears(full);
  const auto has_link = [](const GroupRosterStatement& s, const std::string& who) {
    return std::any_of(s.links.begin(), s.links.end(), [&who](const auto& link) { return link.maker == who; });
  };
  const std::vector<Person*> all = {&bob, &carol, &hikers.dave, &hikers.erin};
  const auto found = std::find_if(all.begin(), all.end(), [&](const Person* p) { return !has_link(full, p->Id()); });
  Person& without = found == all.end() ? carol : **found;
  const auto drafted =
      grs::DraftLinkAdd(maker.roster, test::kGroupId, without.Id(), without.Device().peer_id, std::string(50, 'e'),
                        std::string(64, 'f'), kNowMs + 9'000'000, 5, hikers.book.Lookup(), kNowMs);
  ASSERT_FALSE(drafted);
  EXPECT_EQ(drafted.error().message, kGroupLinkNoRoomError);

  GroupChange link = without.LinkAdd(std::string(50, 'e'));
  link.base_epoch = full.roster_epoch;
  link.expires_at = kNowMs + 9'000'000; // the last to expire
  link = without.Signed(std::move(link));
  owner.Hears(link);
  EXPECT_TRUE(owner.View().LiveLink(std::string(50, 'e')));
  const GroupRosterStatement next = owner.Folds();
  EXPECT_LE(Bytes(next), codec::kMaxStatementBytes);
  EXPECT_TRUE(owner.View().LiveLink(std::string(50, 'e'))) << "another, that expires first, gave way";
  EXPECT_LE(next.links.size(), full.links.size() + 1);
  EXPECT_FALSE(owner.HoldsFoldable());
}

// What gives way before a link does not keep one from being made: accounts removed past the last 30, and hand-overs that no
// statement needs.
TEST_F(GroupStatementRoomTest, ALinkHasTheRoomThatWhatGoesBeforeItWouldLeave) {
  GroupRosterStatement start = Full(200, 9);
  std::erase_if(start.links, [this](const GroupInviteLink& link) { return link.maker == carol.Id(); });
  start.owner_chain = HandedOn(8, 2);
  start = test::SignedStatement(alice, start);
  ASSERT_FALSE(grs::Fits(start, grs::kFreeForNames));
  Device maker(hikers);
  maker.Hears(start);
  const auto drafted =
      grs::DraftLinkAdd(maker.roster, test::kGroupId, carol.Id(), carol.Device().peer_id, std::string(64, 'e'),
                        std::string(64, 'f'), kNowMs + 9'000'000, 5, hikers.book.Lookup(), kNowMs);
  EXPECT_TRUE(drafted) << drafted.error().message;
}

// One from before the most: the owner's next, whatever it is for, is within it, and a member that never had that one takes it.
TEST_F(GroupStatementRoomTest, AStatementOverTheMostGivesWayToOneWithinIt) {
  const GroupRosterStatement over = Full(350, 9);
  ASSERT_GT(Bytes(over), codec::kMaxStatementBytes);
  Device owner(hikers), member(hikers), behind(hikers);
  behind.Hears(Full(40));
  for (Device* d : {&owner, &member}) {
    d->Hears(over);
  }
  const GroupRosterStatement next = owner.Folds();
  EXPECT_GT(next.roster_epoch, over.roster_epoch);
  EXPECT_LE(Bytes(next), codec::kMaxStatementBytes);
  for (Device* d : {&member, &behind}) {
    d->Hears(next);
    EXPECT_EQ(d->View().statement_epoch, next.roster_epoch);
    EXPECT_EQ(Says(*d), Says(owner));
  }
}

// What a removed account's row is for, however old its removal: without it any member may bring them in again.
TEST_F(GroupStatementRoomTest, ARowBelowTheFloorStillKeepsAMemberFromBringingThemBack) {
  for (const bool with_the_row : {true, false}) {
    SCOPED_TRACE(with_the_row);
    GroupRosterStatement s = Full(1, 9);
    s.links.clear();
    s.members = hikers.Statement(1).members;
    s.change_floor_epoch = 9;
    if (!with_the_row) {
      s.removed.clear();
    }
    Device device(hikers);
    device.Hears(test::SignedStatement(alice, s));
    GroupChange add = carol.Add(Gone(0));
    add.base_epoch = 9;
    add = carol.Signed(std::move(add));
    device.Hears(add);
    EXPECT_EQ(device.View().Lists(Gone(0)), !with_the_row);
    EXPECT_EQ(device.Reason(add), with_the_row ? GroupChangeReason::NotReadmitted : GroupChangeReason::None);
  }
}

} // namespace
} // namespace pp::conversation
