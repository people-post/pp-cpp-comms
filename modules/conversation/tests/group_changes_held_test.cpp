// Which changes a device holds of a group (G018): those of people the group knows; and a statement that names what it
// folded and still fits in a message.
#include "conversation/GroupChangePlaces.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "conversation/ProvedChanges.h"
#include "conversation/tests/GroupDeviceTestKit.h"
#include "delivery/ChatPayloadCodec.h"

#include "common/ValueJson.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using test::Device;
using test::Hikers;
using test::kGroupId;
using test::kNowMs;
using test::Named;
using test::Person;
namespace grc = group_change;
namespace grs = group_roster_sync;

class GroupChangesHeldTest : public ::testing::Test {
protected:
  void SetUp() override {
    for (Person* p : {&frank, &gina}) {
      hikers.book.Hold(p->Card());
    }
  }

  /** `rename` as if made against the statement at `epoch`. */
  static GroupChange RenameAt(const Person& who, const uint64_t epoch, const std::string& title,
                              const uint64_t version) {
    GroupChange c = who.Draft(GroupChangeKind::Rename);
    c.base_epoch = epoch;
    c.title = title;
    c.title_version = version;
    return who.Signed(std::move(c));
  }

  /** Held at `device`, whatever places are left there. */
  static void Put(Device& device, const GroupChange& c) {
    ASSERT_TRUE(device.roster.UpsertGroupChange(
        {.group_id = kGroupId, .change_id = grc::Id(c), .change_json = DumpJson(grc::ToJson(c))}));
  }
  grs::ChangeHeld Hold(Device& device, const GroupChange& c) {
    return grs::HoldChange(device.roster, c, hikers.book.Lookup(), kNowMs).value();
  }

  /** `changes` at once, as a burst of them; how many were taken as `how`. */
  size_t HoldAll(Device& device, const std::vector<GroupChange>& changes,
                 const grs::ChangeHeld how = grs::ChangeHeld::Proved) {
    const auto held =
        grs::HoldChanges(device.roster, kGroupId, changes, hikers.book.Lookup(), kNowMs, grs::Holding{}).value();
    return static_cast<size_t>(
        std::count_if(held.begin(), held.end(), [how](const auto& one) { return one.second == how; }));
  }

  /** The statement goes out as the message it is sent as. */
  static bool FitsAMessage(const GroupRosterStatement& statement) {
    Object payload;
    payload.set("control_type", GroupMembershipControlTypeToWire(GroupMembershipControlType::GroupRosterStatement));
    payload.set("detail", group_roster_sync_codec::EncodeStatement(statement));
    ThreadMessage message;
    message.content_type = ChatContentType::System;
    message.text = "Group members updated";
    message.payload_json = DumpJson(payload);
    return delivery::ChatPayloadCodec::EncodeToRow(message).isOk();
  }

  Hikers hikers;
  Person& alice = hikers.alice;
  Person& bob = hikers.bob;
  Person& carol = hikers.carol;
  Person& dave = hikers.dave;
  Person& frank = Named("frank");
  Person& gina = Named("gina");
};

TEST_F(GroupChangesHeldTest, AChangeBySomeoneTheGroupDoesNotKnowIsNotHeld) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  for (const GroupChange& change : {frank.Rename("Mine", 2), frank.Add(gina.Id()), frank.Leave(), frank.LinkAdd("L1"),
                                    frank.LinkRevoke("L2"), frank.Remove(carol.Id())}) {
    const auto received = grs::ReceiveChange(device.roster, change, hikers.book.Lookup(), kNowMs);
    ASSERT_TRUE(received);
    EXPECT_EQ(received->held, grs::ChangeHeld::UnknownSigner) << grc::KindToString(change.kind);
    ASSERT_TRUE(grs::HoldCarried(device.roster, {change}, hikers.book.Lookup(), kNowMs)); // a member hands it on
    device.Recompute();
  }
  hikers.book.cards.erase(frank.Id());
  device.Hears(frank.Rename("No card", 2));
  EXPECT_EQ(device.HeldCount(), 0u);
  EXPECT_EQ(device.Title(), "Hikers");
}

TEST_F(GroupChangesHeldTest, SomeoneRemovedIsKnownAndTheOwnerSettlesWhatTheySigned) {
  Device owner(hikers);
  owner.Hears(hikers.Statement(1));
  const GroupChange removal = bob.Remove(carol.Id());
  owner.Hears(removal);
  const GroupChange late = carol.Rename("Late", 2);
  owner.Hears(late);
  EXPECT_TRUE(owner.Holds(late));
  const GroupRosterStatement next = owner.Folds();
  EXPECT_TRUE(next.Folded(grc::Id(late)));
  const GroupChange later = carol.Rename("Later", 2);
  owner.Hears(later);
  EXPECT_TRUE(owner.Holds(later)) << "the statement's removed list knows her";
  EXPECT_TRUE(owner.Folds().Folded(grc::Id(later)));
}

TEST_F(GroupChangesHeldTest, ANewMembersChangeThatComesBeforeTheirAddComesAgainByCatchUp) {
  const GroupChange add = carol.Add(frank.Id());
  const GroupChange rename = frank.Rename("Frank's", 2);
  Device early(hikers);
  Device whole(hikers);
  for (Device* d : {&early, &whole}) {
    d->Hears(hikers.Statement(1));
  }
  whole.Hears(add);
  whole.Hears(rename);
  early.Hears(rename);
  EXPECT_FALSE(early.Holds(rename));
  early.Hears(add);
  EXPECT_NE(early.State(), whole.State()) << "so the next group copy shows it";
  EXPECT_TRUE(grs::NeedsCatchUp(early.State(), whole.State()));
  early.CatchesUpFrom(whole, dave, carol);
  EXPECT_EQ(early.State(), whole.State());
  EXPECT_EQ(early.Title(), "Frank's");

  Device all_at_once(hikers); // the reply that has both, whichever is first in it
  all_at_once.Hears(hikers.Statement(1));
  all_at_once.CatchesUpFrom(whole, dave, carol);
  EXPECT_EQ(all_at_once.State(), whole.State());
}

TEST_F(GroupChangesHeldTest, WhatANewcomerSignedGoesWithTheAddThatBroughtThemIn) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  const GroupChange add_frank = carol.Add(frank.Id());
  const GroupChange add_gina = frank.Add(gina.Id());
  const GroupChange rename = gina.Rename("Gina's", 2);
  for (const GroupChange& c : {add_frank, add_gina, rename}) {
    device.Hears(c);
  }
  EXPECT_EQ(device.Title(), "Gina's");
  device.Hears(bob.Remove(carol.Id())); // it keeps nothing of Carol's
  EXPECT_FALSE(device.View().Lists(gina.Id()));
  EXPECT_FALSE(device.Holds(add_gina));
  EXPECT_FALSE(device.Holds(rename));
  EXPECT_TRUE(device.Holds(add_frank)) << "Carol's own: she is known, as removed";
}

TEST_F(GroupChangesHeldTest, ANewcomerWhoLeftIsStillKnown) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  const GroupChange add = carol.Add(frank.Id());
  const GroupChange leave = frank.Leave({grc::Id(add)});
  device.Hears(add);
  device.Hears(leave);
  EXPECT_FALSE(device.View().Lists(frank.Id()));
  EXPECT_TRUE(device.Holds(leave)) << "it is what keeps him out";
}

TEST_F(GroupChangesHeldTest, UpToTheBoundAStatementNamesWhatItFoldedForThirtyTwoStatements) {
  Device owner(hikers);
  owner.Hears(hikers.Statement(1, "Hikers", 40));
  for (size_t n = 0; n < kMaxFolded; ++n) {
    Put(owner, RenameAt(carol, 40, "t" + std::to_string(n), 2));
  }
  const GroupRosterStatement next = owner.Folds();
  EXPECT_EQ(next.folded.size(), kMaxFolded);
  EXPECT_EQ(next.change_floor_epoch, next.roster_epoch - kChangeFloorLag);
  EXPECT_TRUE(FitsAMessage(next));
}

TEST_F(GroupChangesHeldTest, HoweverManyChangesAreFoldedTheStatementFitsInAMessage) {
  Device owner(hikers);
  Device member(hikers);
  for (Device* d : {&owner, &member}) {
    d->Hears(hikers.Statement(1, "Hikers", 40));
  }
  GroupRosterStatement last;
  std::vector<GroupChange> sent;
  for (int fold = 0; fold < 14; ++fold) {
    const uint64_t epoch = owner.Metadata().roster_epoch;
    for (int n = 0; n < 128; ++n) {
      sent.push_back(RenameAt(carol, epoch, "r" + std::to_string(fold * 1000 + n), owner.Version() + 1));
      ASSERT_TRUE(grs::HoldChange(owner.roster, sent.back(), hikers.book.Lookup(), kNowMs));
    }
    last = owner.Folds();
    ASSERT_LE(last.folded.size(), kMaxFolded);
    ASSERT_TRUE(FitsAMessage(last)) << "fold " << fold;
    ASSERT_EQ(owner.HeldCount(), 0u) << "all are settled, named or not";
  }
  EXPECT_GT(last.change_floor_epoch, last.roster_epoch - kChangeFloorLag) << "the floor rose for it";
  EXPECT_LT(last.change_floor_epoch, last.roster_epoch) << "no further than it takes";
  member.Hears(last);
  for (size_t n = 0; n < sent.size(); n += 97) {
    member.Hears(sent[n]);
  }
  EXPECT_EQ(member.HeldCount(), 0u) << "one sent again does not count again";
  EXPECT_EQ(member.Title(), owner.Title());
  EXPECT_EQ(member.State(), owner.State());
}

TEST_F(GroupChangesHeldTest, AChangeMadeAgainstTheStatementBeforeIsNeverTooOld) {
  Device owner(hikers);
  Device member(hikers);
  for (Device* d : {&owner, &member}) {
    d->Hears(hikers.Statement(1, "Hikers", 40));
  }
  for (int fold = 0; fold < 3; ++fold) {
    const uint64_t before = owner.Metadata().roster_epoch;
    for (size_t n = 0; n < kMaxFolded; ++n) {
      Put(owner, RenameAt(carol, before, std::to_string(fold) + "/" + std::to_string(n), 2));
    }
    const GroupRosterStatement next = owner.Folds();
    EXPECT_LE(next.change_floor_epoch, before);
    member.Hears(next);
  }
  GroupChange leave = dave.Draft(GroupChangeKind::Leave); // on its way while the owner signed
  leave.base_epoch = owner.Metadata().roster_epoch - 1;
  leave = dave.Signed(std::move(leave));
  GroupChange removal = bob.Draft(GroupChangeKind::Remove);
  removal.base_epoch = leave.base_epoch;
  removal.member = carol.Id();
  removal = bob.Signed(std::move(removal));
  for (Device* d : {&owner, &member}) {
    d->Hears(leave);
    d->Hears(removal);
    EXPECT_FALSE(d->View().Lists(dave.Id()));
    EXPECT_FALSE(d->View().Lists(carol.Id()));
  }
}

/** Everything `view` says of the group, without what each change was judged. */
std::string Roster(const GroupRosterView& view) {
  GroupRosterView only = view;
  only.statement_epoch = 0;
  for (GroupRosterViewMember& m : only.members) {
    m.added_in.clear(); // the add, until a statement says it
  }
  for (auto& [type, entry] : only.entries) {
    entry.change.clear();
  }
  return test::Describe(only, /*with_verdicts=*/false);
}

/** `change` made by `who` against the statement at `epoch`. */
GroupChange At(const uint64_t epoch, const Person& who, GroupChange change) {
  change.base_epoch = epoch;
  return who.Signed(std::move(change));
}

TEST_F(GroupChangesHeldTest, AFoldOfAFullGroupOverAFullStatementSaysAllThatWasHeld) {
  for (const uint64_t made_at : {uint64_t{40}, uint64_t{41}}) { // slow to arrive, or made against the newest statement
    Device owner(hikers);
    Device member(hikers);
    const GroupChange pictured = At(40, carol, carol.SetsPicture(test::PictureAt(3), "Hikers", 1, 40));
    GroupRosterStatement start = hikers.Statement(1, "Hikers", 40);
    start.links = {
        {.link_id = "L1", .secret_hash = "h", .maker = carol.Id(), .expires_at = kNowMs + 1'000'000, .max_uses = 0}};
    start.folded = {{.id = grc::Id(pictured), .base_epoch = 40}}; // by an owner that knows no pictures
    start = test::SignedStatement(alice, start);
    const auto both = [&](const std::function<void(Device&)>& does) {
      does(owner);
      does(member);
    };
    both([&](Device& d) {
      d.Hears(start);
      d.Hears(pictured);
      ASSERT_EQ(d.HeldCount(), 1u) << "kept for its picture";
    });
    const auto fill = [&](const std::vector<GroupChange>& changes, const uint64_t epoch) {
      const uint64_t version = owner.Version() + 1;
      for (const GroupChange& c : changes) {
        both([&](Device& d) {
          ASSERT_EQ(grs::HoldChange(d.roster, c, hikers.book.Lookup(), kNowMs).value(), grs::ChangeHeld::Proved);
        });
      }
      for (int n = 0; owner.HeldCount() < kMaxHeldChanges; ++n) {
        const GroupChange c = RenameAt(carol, epoch, "T" + std::to_string(version) + "/" + std::to_string(n),
                                       version + static_cast<uint64_t>(n % 7));
        both([&](Device& d) { Put(d, c); });
      }
      both([](Device& d) { d.Recompute(); });
    };
    fill({}, 40);
    const GroupRosterStatement first = owner.Folds();
    ASSERT_EQ(first.folded.size(), kMaxFolded);
    member.Hears(first);

    // Each close beside what it closes: an add its leaver keeps; someone who left, was added again and left again;
    // someone removed, re-admitted and removed again. With them people who joined by a link, and a claim of an epoch to come.
    const Person& erin = hikers.erin;
    const GroupChange kept = At(made_at, dave, dave.Add(frank.Id(), "by-dave"));
    const GroupChange again = At(made_at, carol, carol.Add(erin.Id(), "again"));
    const GroupChange came = At(made_at, carol, carol.Add(gina.Id(), "came"));
    const GroupChange out = At(made_at, bob, bob.Remove(gina.Id(), {grc::Id(came)}));
    const GroupChange back = At(made_at, bob, bob.Add(gina.Id(), "back", grc::Id(out)));
    std::vector<GroupChange> changes = {kept,
                                        At(made_at, dave, dave.Leave({}, {grc::Id(kept)})),
                                        At(made_at, erin, erin.Leave()),
                                        again,
                                        At(made_at, erin, erin.Leave({grc::Id(again)})),
                                        came,
                                        out,
                                        back,
                                        At(made_at, bob, bob.Remove(gina.Id(), {grc::Id(back)})),
                                        RenameAt(carol, 1'000'000, "From an epoch to come", owner.Version() + 9)};
    for (int n = 0; n < 20; ++n) {
      changes.push_back(At(made_at, carol, carol.AddByLink("account:joined-" + std::to_string(n), "L1")));
    }
    fill(changes, made_at);
    const std::string held = Roster(owner.View());
    ASSERT_TRUE(owner.View().Lists(frank.Id()));
    ASSERT_FALSE(owner.View().Lists(erin.Id()));
    ASSERT_FALSE(owner.View().Lists(gina.Id()));
    ASSERT_EQ(owner.Title(), "From an epoch to come");

    const GroupRosterStatement second = owner.Folds();
    EXPECT_LE(second.folded.size(), kMaxFolded);
    EXPECT_LE(second.change_floor_epoch, first.roster_epoch);
    EXPECT_TRUE(FitsAMessage(second));
    member.Hears(second);
    both([&](Device& d) {
      EXPECT_EQ(Roster(d.View()), held) << "made at " << made_at;
      EXPECT_FALSE(d.HoldsFoldable()) << "one fold is all it takes";
      EXPECT_EQ(d.State(), owner.State());
      for (const GroupChange& c : changes) {
        d.Hears(c);
      }
      EXPECT_EQ(Roster(d.View()), held) << "and none of them counts again";
    });
  }
}

TEST_F(GroupChangesHeldTest, WhatTakesSomeoneOutFitsPastThePlacesForAny) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  const Person& erin = hikers.erin;
  constexpr size_t kRest = kPlacesForAny;
  for (size_t n = 0; n < kRest; ++n) {
    ASSERT_EQ(Hold(device, RenameAt(carol, 5, std::to_string(n), 2)), grs::ChangeHeld::Proved) << n;
  }
  EXPECT_EQ(Hold(device, carol.Add(frank.Id())), grs::ChangeHeld::Refused);
  EXPECT_EQ(Hold(device, alice.Rename("Alice's", 9)), grs::ChangeHeld::Refused) << "whoever's it is";
  EXPECT_EQ(Hold(device, carol.Remove(dave.Id())), grs::ChangeHeld::Refused) << "she may remove no one";
  EXPECT_EQ(Hold(device, bob.Remove(frank.Id())), grs::ChangeHeld::Refused) << "he is not in";
  EXPECT_EQ(Hold(device, dave.Leave()), grs::ChangeHeld::Proved);
  EXPECT_EQ(Hold(device, bob.Remove(carol.Id())), grs::ChangeHeld::Proved) << "she who fills it too";
  GroupChange again = dave.Draft(GroupChangeKind::Leave);
  again.at += 1;
  EXPECT_EQ(Hold(device, dave.Signed(again)), grs::ChangeHeld::Refused) << "once each";
  hikers.book.cards.erase(erin.Id());
  EXPECT_EQ(Hold(device, erin.Leave()), grs::ChangeHeld::Refused) << "not proved here, it takes nobody out";
  hikers.book.Hold(erin.Card());
  EXPECT_EQ(Hold(device, erin.Leave()), grs::ChangeHeld::Proved);
  device.Recompute();
  EXPECT_FALSE(device.View().Lists(dave.Id()));
  EXPECT_FALSE(device.View().Lists(carol.Id()));
  EXPECT_EQ(device.HeldCount(), kRest + 3);
  EXPECT_FALSE(grs::TakesAMemberOut(device.roster, dave.Signed(again), hikers.book.Lookup(), kNowMs)) << "he is out";
}

TEST_F(GroupChangesHeldTest, OnlyWhatReallyTakesSomeoneOutHasThosePlaces) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  const Person& erin = hikers.erin;
  const auto takes_out = [&](const GroupChange& c) {
    return grs::TakesAMemberOut(device.roster, c, hikers.book.Lookup(), kNowMs);
  };
  EXPECT_TRUE(takes_out(erin.Leave()));
  EXPECT_TRUE(takes_out(bob.Remove(erin.Id())));
  EXPECT_TRUE(takes_out(alice.Remove(bob.Id())));
  EXPECT_FALSE(takes_out(bob.Remove(alice.Id()))) << "nobody removes the owner";
  EXPECT_FALSE(takes_out(alice.Leave())) << "who does not leave either";
  EXPECT_FALSE(takes_out(carol.Remove(erin.Id())));
  EXPECT_FALSE(takes_out(erin.Rename("Out", 2)));

  // An add held of them that it does not name would keep them in.
  const GroupChange add = carol.Add(frank.Id());
  device.Hears(add);
  EXPECT_FALSE(takes_out(frank.Leave()));
  EXPECT_TRUE(takes_out(frank.Leave({grc::Id(add)})));
  EXPECT_TRUE(takes_out(bob.Remove(frank.Id(), {grc::Id(add)})));
  EXPECT_TRUE(takes_out(bob.Remove(frank.Id()))) << "a member's add gives way to a removal that does not name it";
  const GroupChange by_admin = bob.Add(gina.Id());
  device.Hears(by_admin);
  EXPECT_FALSE(takes_out(alice.Remove(gina.Id()))) << "an admin's does not";
  const GroupChange bob_left = bob.Leave({}, {grc::Id(by_admin)});
  device.Hears(bob_left);
  ASSERT_TRUE(device.View().Lists(gina.Id()));
  EXPECT_FALSE(takes_out(alice.Remove(gina.Id()))) << "nor once the admin is out: the statement has him as one";
  EXPECT_TRUE(takes_out(alice.Remove(gina.Id(), {grc::Id(by_admin)})));

  // From a device that is off its signer's card it does not count, and with no card here it does not yet.
  hikers.book.Hold(erin.Card({"1", "2"}, 1000));
  const GroupChange off_card = erin.Leave({}, {}, "2");
  EXPECT_TRUE(takes_out(off_card));
  GroupChange with_old_card = off_card; // proved by the card it brings, off the newer one here
  with_old_card.signer_card = erin.Card({"1", "2"}, 1000);
  hikers.book.Hold(erin.Card({"1"}, 2000));
  EXPECT_FALSE(takes_out(with_old_card));
  hikers.book.cards.erase(bob.Id());
  hikers.book.cards.erase(erin.Id());
  EXPECT_FALSE(takes_out(erin.Leave()));
  EXPECT_FALSE(takes_out(bob.Remove(erin.Id())));
}

TEST_F(GroupChangesHeldTest, ALeaveTheStatementSettledTakesNobodyOut) {
  Device device(hikers);
  const GroupChange leave = hikers.erin.Leave();
  GroupRosterStatement back = hikers.Statement(1); // she left, and the owner took her in again
  back.folded = {{.id = grc::Id(leave), .base_epoch = leave.base_epoch}};
  device.Hears(test::SignedStatement(alice, back));
  EXPECT_FALSE(grs::TakesAMemberOut(device.roster, leave, hikers.book.Lookup(), kNowMs));
  EXPECT_TRUE(grs::TakesAMemberOut(device.roster, dave.Leave(), hikers.book.Lookup(), kNowMs));
}

TEST_F(GroupChangesHeldTest, OnesWhoWereRemovedAreAmongTheOthers) {
  Device device(hikers);
  GroupRosterStatement start = hikers.Statement(1);
  start.removed = {{.identity = frank.Id(), .removal = std::string(64, 'a'), .removed_by = bob.Id()}};
  device.Hears(test::SignedStatement(alice, start));
  size_t taken = 0;
  for (int n = 0; n < 100; ++n) {
    taken += Hold(device, frank.Rename(std::to_string(n), 2)) == grs::ChangeHeld::Proved ? 1 : 0;
  }
  EXPECT_EQ(taken, kPlacesOfOutsiders);
  EXPECT_EQ(Hold(device, carol.Rename("Carol's", 2)), grs::ChangeHeld::Proved);
}

TEST_F(GroupChangesHeldTest, AReplyOfAFullGroupIsHeldWhole) {
  Device whole(hikers);
  Device empty(hikers);
  for (Device* d : {&whole, &empty}) {
    d->Hears(hikers.Statement(1));
  }
  constexpr size_t kRest = kPlacesForAny;
  std::vector<GroupChange> all;
  for (size_t n = 0; n < kRest; ++n) {
    all.push_back(RenameAt(bob, 5, std::to_string(n), 2));
  }
  const std::vector<GroupChange> closes = {hikers.erin.Leave(), dave.Leave(), bob.Remove(carol.Id())};
  for (const GroupChange& c : all) {
    ASSERT_EQ(Hold(whole, c), grs::ChangeHeld::Proved);
  }
  for (const GroupChange& c : closes) {
    ASSERT_EQ(Hold(whole, c), grs::ChangeHeld::Proved);
  }
  all.insert(all.begin(), closes.begin(), closes.end()); // whichever way it lists them
  ASSERT_TRUE(grs::HoldCarried(empty.roster, all, hikers.book.Lookup(), kNowMs));
  whole.Recompute();
  empty.Recompute();
  EXPECT_EQ(empty.HeldCount(), kRest + closes.size());
  EXPECT_EQ(empty.State(), whole.State());
}

TEST_F(GroupChangesHeldTest, EveryoneWhoWasInOrIsBroughtInCanGoOut) {
  // Carol brings in as many of her own as she can, they leave, and she brings in more, until nothing more is taken.
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  size_t brought = 0;
  bool signed_since = false;
  for (size_t taken = 1, next = 0; taken > 0; brought += taken) {
    std::vector<GroupChange> adds;
    std::map<std::string, GroupChange> leaves;
    for (size_t n = device.View().members.size(); n < kMaxGroupMembers; ++n, ++next) {
      const Person& one = Named("hers-" + std::to_string(next));
      hikers.book.Hold(one.Card());
      adds.push_back(carol.Add(one.Id(), "n" + std::to_string(next)));
      leaves.emplace(one.Id(), one.Leave({grc::Id(adds.back())}));
    }
    taken = HoldAll(device, adds);
    device.Recompute();
    std::vector<GroupChange> leave;
    for (const GroupRosterViewMember& m : device.View().members) {
      if (const auto one = leaves.find(m.identity); one != leaves.end()) {
        leave.push_back(one->second);
      }
    }
    EXPECT_EQ(leave.size(), taken);
    ASSERT_EQ(HoldAll(device, leave), leave.size());
    device.Recompute();
    EXPECT_EQ(device.View().members.size(), 5u);
    if (brought + taken > kPlacesOfOutsiders + 40 && brought + taken < kPlacesForAny - 1 && !signed_since) {
      signed_since = Hold(device, Named("hers-0").Rename("She left", 2)) == grs::ChangeHeld::Proved;
      EXPECT_TRUE(signed_since) << "the leaves that took their signers out are not among the 64";
    }
  }
  EXPECT_EQ(brought, kPlacesForAny - 1) << "but for hers, each took a place, whoever left since";
  EXPECT_EQ(Hold(device, Named("hers-0").Rename("Still here", 2)), grs::ChangeHeld::Refused);
  for (const Person* one : {&dave, &hikers.erin}) {
    EXPECT_EQ(Hold(device, one->Leave()), grs::ChangeHeld::Proved);
  }
  EXPECT_EQ(Hold(device, bob.Remove(carol.Id())), grs::ChangeHeld::Proved);
  EXPECT_LT(device.HeldCount(), kMaxHeldChanges);
  device.Recompute();
  EXPECT_EQ(device.View().members.size(), 2u) << "Alice and Bob";
}

TEST_F(GroupChangesHeldTest, LeavesThatAreNotProvedTakeNoPlaceFromTheOthers) {
  // Accounts Carol brings in leave from devices no card of theirs lists, and Bob removes each of them.
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  std::map<std::string, std::pair<const Person*, std::string>> hers;
  std::vector<GroupChange> adds;
  for (size_t n = 0; n < kPlacesForAny - 30; ++n) {
    const Person& one = Named("hers-" + std::to_string(n));
    hikers.book.Hold(one.Card());
    adds.push_back(carol.Add(one.Id(), "n" + std::to_string(n)));
    hers[one.Id()] = {&one, grc::Id(adds.back())};
  }
  ASSERT_EQ(HoldAll(device, adds), adds.size());
  device.Recompute();
  size_t unproved = 0;
  size_t removed = 0;
  for (bool any = true; any;) { // those who found the group full come in as the others go
    std::vector<GroupChange> leaves;
    std::vector<GroupChange> removals;
    for (const GroupRosterViewMember& m : device.View().members) {
      if (const auto one = hers.find(m.identity); one != hers.end()) {
        const auto& [person, add] = one->second;
        leaves.push_back(person->Leave({add}, {}, "a device on no card"));
        removals.push_back(bob.Remove(m.identity, {add}));
      }
    }
    unproved += HoldAll(device, leaves, grs::ChangeHeld::NoCard);
    ASSERT_EQ(HoldAll(device, removals), removals.size());
    removed += removals.size();
    any = !removals.empty();
    device.Recompute();
  }
  EXPECT_EQ(removed, adds.size());
  EXPECT_EQ(unproved, 30u) << "among the places for any change";
  EXPECT_EQ(Hold(device, dave.Leave()), grs::ChangeHeld::Proved);
  EXPECT_EQ(Hold(device, bob.Remove(carol.Id())), grs::ChangeHeld::Proved);
}

TEST_F(GroupChangesHeldTest, WhatAFoldDoesNotSettleIsBounded) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  hikers.book.cards.erase(carol.Id());
  size_t unproved = 0;
  size_t revokes = 0;
  for (int n = 0; n < 200; ++n) {
    unproved += Hold(device, carol.Rename("C" + std::to_string(n), 2)) == grs::ChangeHeld::NoCard ? 1 : 0;
    revokes += Hold(device, dave.LinkRevoke("no-such-" + std::to_string(n))) == grs::ChangeHeld::Proved ? 1 : 0;
  }
  EXPECT_EQ(unproved + revokes, kPlacesUnsettled);
  EXPECT_GT(unproved, 0u);
  EXPECT_GT(revokes, 0u);
  size_t rest = 0;
  while (Hold(device, RenameAt(dave, 5, std::to_string(rest), 2)) == grs::ChangeHeld::Proved) {
    ++rest;
  }
  EXPECT_EQ(rest, kPlacesForAny - kPlacesUnsettled);
  device.Recompute();
  (void)device.Folds();
  EXPECT_EQ(device.HeldCount(), kPlacesUnsettled);
  EXPECT_EQ(Hold(device, hikers.erin.Rename("Erin's", 9)), grs::ChangeHeld::Proved) << "a fold makes room";
}

TEST_F(GroupChangesHeldTest, WhoLeavesAgainAfterTheyWereAddedAgainHasAPlace) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  const GroupChange first = carol.Add(frank.Id(), "first");
  const GroupChange second = dave.Add(frank.Id(), "second");
  device.Hears(first);
  device.Hears(frank.Leave({grc::Id(first)}));
  device.Hears(second);
  ASSERT_TRUE(device.View().Lists(frank.Id()));
  for (int n = 0; Hold(device, RenameAt(bob, 5, std::to_string(n), 2)) == grs::ChangeHeld::Proved; ++n) {
  }
  const GroupChange again = frank.Leave({grc::Id(first), grc::Id(second)});
  EXPECT_TRUE(grs::TakesAMemberOut(device.roster, again, hikers.book.Lookup(), kNowMs));
  EXPECT_EQ(Hold(device, again), grs::ChangeHeld::Proved);
  device.Recompute();
  EXPECT_FALSE(device.View().Lists(frank.Id()));
}

TEST_F(GroupChangesHeldTest, AnEndingHasAPlaceForWhatItUndoes) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  const GroupChange by_member = carol.Add(frank.Id());
  const GroupChange by_admin = bob.Add(gina.Id());
  device.Hears(by_member);
  device.Hears(by_admin);
  std::vector<GroupChange> renames;
  for (size_t n = 0; n < kPlacesForAny; ++n) {
    renames.push_back(RenameAt(carol, 5, std::to_string(n), 2));
  }
  ASSERT_EQ(HoldAll(device, renames), kPlacesForAny - 2);
  EXPECT_EQ(Hold(device, frank.Leave()), grs::ChangeHeld::Refused) << "it names no add";
  EXPECT_EQ(Hold(device, alice.Remove(gina.Id())), grs::ChangeHeld::Refused);
  EXPECT_EQ(Hold(device, bob.Remove(frank.Id())), grs::ChangeHeld::Proved) << "R2: a member's add gives way unnamed";
  EXPECT_EQ(Hold(device, gina.Leave({grc::Id(by_admin)})), grs::ChangeHeld::Proved);
  device.Recompute();
  EXPECT_FALSE(device.View().Lists(frank.Id()));
  EXPECT_FALSE(device.View().Lists(gina.Id()));
}

TEST_F(GroupChangesHeldTest, WhatSomeoneSignedWhileInIsHandedOnWholeOnceTheyAreOut) {
  Device whole(hikers);
  Device empty(hikers);
  whole.Hears(hikers.Statement(1));
  empty.Hears(hikers.Statement(1));
  const GroupChange add = carol.Add(frank.Id());
  whole.Hears(add);
  std::vector<GroupChange> renames;
  for (size_t n = 0; n < kPlacesOfOutsiders + 20; ++n) {
    renames.push_back(RenameAt(frank, 5, std::to_string(n), 2));
  }
  ASSERT_EQ(HoldAll(whole, renames), renames.size());
  whole.Hears(bob.Remove(frank.Id(), {grc::Id(add)}));
  EXPECT_EQ(Hold(whole, RenameAt(frank, 5, "One more", 2)), grs::ChangeHeld::Refused) << "he is out, with more than 64";
  ASSERT_TRUE(grs::HoldCarried(empty.roster, grs::HeldChanges(whole.roster, kGroupId), hikers.book.Lookup(), kNowMs));
  empty.Recompute();
  EXPECT_EQ(empty.State(), whole.State());
}

TEST_F(GroupChangesHeldTest, PeopleTheGroupDoesNotKnowTakeNoPlaceFromTheOthersInABatch) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  hikers.book.cards.erase(carol.Id());
  std::vector<GroupChange> all;
  for (size_t n = 0; n < kPlacesUnsettled; ++n) {
    all.push_back(RenameAt(frank, 5, std::to_string(n), 2));
  }
  for (size_t n = 0; n < 10; ++n) {
    all.push_back(RenameAt(carol, 5, std::to_string(n), 2));
  }
  EXPECT_EQ(HoldAll(device, all, grs::ChangeHeld::NoCard), 10u);
  EXPECT_EQ(device.HeldCount(), 10u);
}

TEST_F(GroupChangesHeldTest, AnAddThatMakesAPairIsAmongTheUnsettledAllTheSame) {
  // Erin leaves and is added again and again; of each two adds one is by Dave, whose card is not here.
  for (const bool leaves_first : {false, true}) {
    Device device(hikers);
    device.Hears(hikers.Statement(1));
    hikers.book.Hold(dave.Card());
    std::vector<GroupChange> proved;
    std::vector<GroupChange> unproved;
    std::vector<GroupChange> leaves;
    for (size_t n = 0; n < 100; ++n) {
      proved.push_back(carol.Add(hikers.erin.Id(), "c" + std::to_string(n)));
      unproved.push_back(dave.Add(hikers.erin.Id(), "d" + std::to_string(n)));
      leaves.push_back(hikers.erin.Leave({grc::Id(proved.back()), grc::Id(unproved.back())}));
    }
    hikers.book.cards.erase(dave.Id());
    size_t taken = 0;
    if (leaves_first) {
      (void)HoldAll(device, leaves);
      taken = HoldAll(device, unproved, grs::ChangeHeld::NoCard);
      (void)HoldAll(device, proved);
    } else {
      (void)HoldAll(device, proved);
      (void)HoldAll(device, leaves);
      taken = HoldAll(device, unproved, grs::ChangeHeld::NoCard);
    }
    EXPECT_EQ(taken, kPlacesUnsettled) << leaves_first;
  }
  hikers.book.Hold(dave.Card());
}

TEST_F(GroupChangesHeldTest, WhenAllThePlacesAreTakenNothingIsComputed) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  for (size_t n = 0; n < kMaxHeldChanges; ++n) {
    Put(device, RenameAt(carol, 5, std::to_string(n), 2));
  }
  size_t asked = 0;
  const GroupCardLookup cards = [&](const std::string& account) {
    ++asked;
    return hikers.book.Lookup()(account);
  };
  EXPECT_EQ(grs::HoldChange(device.roster, dave.Leave(), cards, kNowMs).value(), grs::ChangeHeld::Refused);
  EXPECT_EQ(asked, 1u) << "his own card, to prove it; no roster of the 512";
}

TEST_F(GroupChangesHeldTest, OfTwoCopiesTheCardIsKept) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  hikers.book.cards.erase(carol.Id());
  const GroupChange bare = carol.Rename("Carol's", 2);
  GroupChange with_card = bare;
  with_card.signer_card = carol.Card();
  EXPECT_EQ(HoldAll(device, {bare, with_card}), 1u);
  EXPECT_TRUE(grs::HeldChanges(device.roster, kGroupId).at(0).signer_card);
}

TEST_F(GroupChangesHeldTest, WhoIsBackBecauseTheirLeaveNoLongerCountsCanStillBeTakenOut) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  hikers.book.Hold(dave.Card({"1", "2"}, 1000));
  device.Hears(dave.Leave({}, {}, "2"));
  std::vector<GroupChange> renames;
  for (size_t n = 0; n <= kPlacesForAny; ++n) {
    renames.push_back(RenameAt(carol, 5, std::to_string(n), 2));
  }
  ASSERT_EQ(HoldAll(device, renames), kPlacesForAny) << "his leave is beside them";
  hikers.book.Hold(dave.Card({"1"}, 2000)); // the device he left from is off his card
  device.Recompute();
  ASSERT_TRUE(device.View().Lists(dave.Id()));
  EXPECT_EQ(Hold(device, bob.Remove(dave.Id())), grs::ChangeHeld::Proved);
  device.Recompute();
  EXPECT_FALSE(device.View().Lists(dave.Id()));
}

TEST_F(GroupChangesHeldTest, WhatOneDeviceHoldsAnotherTakesInAnyOrder) {
  for (int seed = 0; seed < 6; ++seed) {
    std::mt19937 random(static_cast<unsigned>(seed));
    const auto pick = [&random](const size_t below) { return static_cast<size_t>(random() % below); };
    Device first(hikers);
    first.Hears(hikers.Statement(1));
    // Few accounts, added again and again by some, leaving and being removed by what each knows then; and renames.
    const std::vector<Person*> about = {&frank, &gina, &dave, &hikers.erin, &Named("x-1"), &Named("x-2")};
    std::map<std::string, std::vector<std::string>> adds;
    std::vector<GroupChange> burst;
    for (Person* p : about) {
      hikers.book.Hold(p->Card());
    }
    for (int n = 0; n < 450; ++n) {
      const Person& one = *about[pick(about.size())];
      const auto& known = adds[one.Id()];
      std::vector<std::string> named;
      std::copy_if(known.begin(), known.end(), std::back_inserter(named), [&](const auto&) { return pick(4) > 0; });
      named.resize(std::min(named.size(), grc::kMaxNamedChanges));
      GroupChange c;
      switch (pick(6)) {
        case 0:
        case 1:
          c = (pick(2) ? carol : bob).Add(one.Id(), std::to_string(n));
          break;
        case 2:
          c = one.Leave(named);
          break;
        case 3:
          c = bob.Remove(one.Id(), named);
          break;
        default:
          c = RenameAt(carol, 5, std::to_string(n), 2);
      }
      c.at += n;
      const Person& signer = c.signer == bob.Id() ? bob : c.signer == carol.Id() ? carol : one;
      c = signer.Signed(std::move(c));
      burst.push_back(c);
      if (c.kind == GroupChangeKind::Add) {
        adds[one.Id()].push_back(grc::Id(c));
      }
      if (pick(12) == 0) {
        (void)HoldAll(first, burst);
        first.Recompute();
        burst.clear();
      }
    }
    first.Recompute();
    std::vector<GroupChange> all = grs::HeldChanges(first.roster, kGroupId);
    ASSERT_GT(all.size(), kPlacesForAny) << seed;
    std::shuffle(all.begin(), all.end(), random);
    Device whole(hikers);
    Device in_pages(hikers);
    whole.Hears(hikers.Statement(1));
    in_pages.Hears(hikers.Statement(1));
    ASSERT_TRUE(grs::HoldCarried(whole.roster, all, hikers.book.Lookup(), kNowMs));
    whole.Recompute();
    EXPECT_EQ(whole.HeldCount(), first.HeldCount()) << seed;
    EXPECT_EQ(whole.State(), first.State()) << seed;
    for (int sweep = 0; sweep < 3; ++sweep) { // one whose add had not come is asked for again
      for (size_t at = 0; at < all.size(); at += 40) {
        const std::vector<GroupChange> page(all.begin() + static_cast<std::ptrdiff_t>(at),
                                            all.begin() + static_cast<std::ptrdiff_t>(std::min(at + 40, all.size())));
        ASSERT_TRUE(grs::HoldCarried(in_pages.roster, page, hikers.book.Lookup(), kNowMs));
        in_pages.Recompute();
      }
    }
    EXPECT_EQ(in_pages.State(), first.State()) << seed;
  }
}

TEST_F(GroupChangesHeldTest, AccountsThatAreNotInAddAFewAndPushNobodyOutOrIn) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  const GroupChange add_frank = carol.Add(frank.Id());
  const GroupChange add_gina = frank.Add(gina.Id());
  for (const GroupChange& c :
       {add_frank, add_gina, bob.Remove(frank.Id(), {grc::Id(add_frank)}, {grc::Id(add_gina)})}) {
    device.Hears(c);
  }
  int64_t at = kNowMs;
  size_t taken = 0;
  for (int n = 0; n < 200; ++n) {
    GroupChange c = frank.Draft(GroupChangeKind::Leave);
    c.at = ++at;
    taken += Hold(device, frank.Signed(std::move(c))) == grs::ChangeHeld::Proved ? 1 : 0;
  }
  EXPECT_LE(taken, kPlacesOfOutsiders);
  std::vector<GroupChange> renames;
  for (size_t n = 0; n < kPlacesForAny; ++n) {
    renames.push_back(RenameAt(dave, 5, std::to_string(n), 2));
  }
  EXPECT_GE(HoldAll(device, renames), kPlacesForAny - 2 - kPlacesOfOutsiders);
  EXPECT_EQ(Hold(device, hikers.erin.Rename("Erin's", 9)), grs::ChangeHeld::Refused);
  device.Recompute();
  EXPECT_TRUE(device.View().Lists(gina.Id())) << "whom he brought in, and the removal kept";
  EXPECT_FALSE(device.View().Lists(frank.Id()));
}

TEST_F(GroupChangesHeldTest, ATitleGivesWayOnceItsRenameIsTooOldForEveryone) {
  // A rename counts here; the owner never could judge it (no card there), and its floor goes over it.
  Device owner(hikers);
  Device member(hikers);
  for (Device* d : {&owner, &member}) {
    d->Hears(hikers.Statement(1, "Hikers", 40));
  }
  const GroupChange late = RenameAt(dave, 40, "Dave's", 900'000);
  member.Hears(late);
  ASSERT_EQ(member.Title(), "Dave's");
  for (int fold = 0; fold < 3; ++fold) {
    const uint64_t epoch = owner.Metadata().roster_epoch;
    for (size_t n = 0; n < 448; ++n) {
      const GroupChange c =
          RenameAt(carol, epoch, "C" + std::to_string(fold) + "/" + std::to_string(n), 2 + static_cast<uint64_t>(fold));
      Put(owner, c);
      Put(member, c);
    }
    member.Hears(owner.Folds());
  }
  EXPECT_FALSE(member.Holds(late));
  EXPECT_EQ(member.Title(), owner.Title()) << "nobody shows it any more";
  EXPECT_EQ(member.State(), owner.State());
  // The owner's own rename, which came as its message, stands as before.
  ASSERT_TRUE(member.Hears("Alice's", member.Version() + 1));
  member.Recompute();
  EXPECT_EQ(member.Title(), "Alice's");
}

TEST_F(GroupChangesHeldTest, ChangesThatSayALaterEpochAreAllNamed) {
  Device owner(hikers);
  owner.Hears(hikers.Statement(1, "Hikers", 40));
  std::vector<GroupChangeVerdict> verdicts;
  for (size_t n = 0; n < kMaxFolded; ++n) {
    std::string id = std::to_string(1000 + n);
    verdicts.push_back({.id = std::string(60, '0') + id,
                        .signer = carol.Id(),
                        .base_epoch = 1'000'000,
                        .status = GroupChangeStatus::Superseded,
                        .reason = GroupChangeReason::LostRename});
  }
  GroupRosterView view = owner.View();
  view.verdicts = verdicts;
  const GroupRosterStatement held = *grs::Held(owner.Metadata());
  GroupRosterStatement next = held;
  next.roster_epoch += 1;
  FoldInto(held, view, next);
  EXPECT_EQ(next.folded.size(), kMaxFolded);
  EXPECT_LE(next.change_floor_epoch, next.roster_epoch);
  EXPECT_TRUE(group_roster_statement::Verify(test::SignedStatement(alice, next), alice.Id()));
  EXPECT_TRUE(FitsAMessage(next));
}

TEST_F(GroupChangesHeldTest, AnAskThatChangedNothingWaitsLongerForTheSameReason) {
  using Limiter = grs::CatchUpLimiter;
  const grs::CatchUpReason same{.ours = {.statement_epoch = 5, .changes_hash = "ours"},
                                .theirs = {.statement_epoch = 5, .changes_hash = "theirs"}};
  Limiter limiter;
  int64_t now = 1'000;
  size_t asked = 0;
  for (const int64_t end = now + 24 * 60 * 60'000; now < end; now += 1'000) { // a copy a second for a day
    asked += limiter.Allow(kGroupId, now, same) ? 1 : 0;
  }
  EXPECT_GE(asked, 24u) << "a lost reply does not end it";
  EXPECT_LE(asked, 27u) << "30 s, 5 min, then once an hour";
  grs::CatchUpReason moved = same;
  moved.ours.changes_hash = "ours, moved";
  now += Limiter::kCatchUpGapMs;
  EXPECT_TRUE(limiter.Allow(kGroupId, now, moved)) << "another state is another reason";
  moved.theirs.changes_hash = "theirs, moved";
  EXPECT_FALSE(limiter.Allow(kGroupId, now + 1, moved)) << "still one per gap, whatever the reason";
  now += Limiter::kCatchUpGapMs;
  EXPECT_TRUE(limiter.Allow(kGroupId, now)) << "with no reason given, the gap alone";
  now += Limiter::kCatchUpGapMs;
  EXPECT_FALSE(limiter.Allow(kGroupId, now, same));
  limiter.Forget(kGroupId); // a card came: what the ask brings may count now
  EXPECT_TRUE(limiter.Allow(kGroupId, now, same));
}

TEST_F(GroupChangesHeldTest, ASignatureIsCheckedOnceAndOnlyTheSameOneIsRemembered) {
  ProvedChanges proved;
  const GroupChange change = carol.Rename("Climbers", 2);
  const std::string id = grc::Id(change);
  const AccountCardDevice device = carol.Device().Entry();
  EXPECT_TRUE(proved.Proves(change, id, device));
  EXPECT_TRUE(proved.Proves(change, id, device));
  EXPECT_EQ(proved.Checked(), 1u);

  GroupChange forged = change; // the same change and id, with a signature by another key
  forged.signature_b64 = dave.Signed(change).signature_b64;
  EXPECT_FALSE(proved.Proves(forged, id, device));
  EXPECT_FALSE(proved.Proves(forged, id, device));
  EXPECT_EQ(proved.Checked(), 3u) << "a bad one is not remembered";
  AccountCardDevice other_key = device;
  other_key.signing_public_key_b64 = dave.Device().Entry().signing_public_key_b64;
  EXPECT_FALSE(proved.Proves(change, id, other_key)) << "a newer card may list the device with another key";
  AccountCardDevice other_device = device;
  other_device.peer_id = dave.Device().peer_id;
  EXPECT_FALSE(proved.Proves(change, id, other_device));
  EXPECT_TRUE(proved.Proves(change, id, device));
  EXPECT_EQ(proved.Checked(), 5u);
}

} // namespace
} // namespace pp::conversation
