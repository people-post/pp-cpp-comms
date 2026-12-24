// Which changes a device holds of a group (G018): those of people the group knows; and a statement that names what it
// folded and still fits in a message.
#include "conversation/GroupRosterSyncCodec.h"
#include "conversation/ProvedChanges.h"
#include "conversation/tests/GroupDeviceTestKit.h"
#include "delivery/ChatPayloadCodec.h"

#include "common/ValueJson.h"

#include <gtest/gtest.h>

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
    ASSERT_TRUE(
        grs::HoldChange(owner.roster, RenameAt(carol, 40, "t" + std::to_string(n), 2), hikers.book.Lookup(), kNowMs));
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
      ASSERT_TRUE(grs::HoldChange(owner.roster,
                                  RenameAt(carol, before, std::to_string(fold) + "/" + std::to_string(n), 2),
                                  hikers.book.Lookup(), kNowMs));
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

TEST_F(GroupChangesHeldTest, WhatOneFoldCannotNameIsNamedByTheNextAndNothingNamedIsForgotten) {
  Device owner(hikers);
  owner.Hears(hikers.Statement(1, "Hikers", 40));
  const GroupRosterStatement held = *grs::Held(owner.Metadata());
  const auto verdicts = [&](const size_t from, const size_t to) {
    std::vector<GroupChangeVerdict> out;
    for (size_t n = from; n < to; ++n) {
      out.push_back({.id = std::string(60, '0') + std::to_string(9999 - n),
                     .signer = carol.Id(),
                     .base_epoch = 40,
                     .status = GroupChangeStatus::Superseded,
                     .reason = GroupChangeReason::LostRename});
    }
    return out;
  };
  GroupRosterView view = owner.View();
  view.verdicts = verdicts(0, 100);
  GroupRosterStatement first = held;
  first.roster_epoch = 40; // the same epoch: nothing else new to say yet
  FoldInto(held, view, first);
  ASSERT_EQ(first.folded.size(), 100u);
  view.verdicts = verdicts(100, 700);
  GroupRosterStatement second = first;
  second.roster_epoch = 41;
  FoldInto(first, view, second);
  EXPECT_EQ(second.folded.size(), kMaxFolded);
  for (const GroupFoldedChange& f : first.folded) {
    EXPECT_TRUE(second.Folded(f.id)) << "named before, still named";
  }
  EXPECT_EQ(second.change_floor_epoch, 40u);
}

TEST_F(GroupChangesHeldTest, WhatAFoldLeavesForTheNextIsNotInItsStatementAndNothingCountsTwice) {
  // More than one statement names: people joined by a link, a removal, a leave, renames and a picture among them.
  Device owner(hikers);
  Device member(hikers);
  GroupRosterStatement start = hikers.Statement(1);
  start.links = {
      {.link_id = "L1", .secret_hash = "h", .maker = carol.Id(), .expires_at = kNowMs + 1'000'000, .max_uses = 0}};
  start = test::SignedStatement(alice, start);
  std::vector<GroupChange> all;
  for (int n = 0; n < 30; ++n) {
    all.push_back(carol.AddByLink("account:joined-" + std::to_string(n), "L1"));
  }
  all.push_back(bob.Remove(hikers.erin.Id()));
  all.push_back(dave.Leave());
  all.push_back(carol.SetsPicture(test::PictureAt(1), "Hikers", 1));
  for (int n = 0; n < 700; ++n) {
    all.push_back(carol.Rename("T" + std::to_string(n), 2 + static_cast<uint64_t>(n % 5)));
  }
  for (Device* d : {&owner, &member}) {
    d->Hears(start);
  }
  for (const GroupChange& c : all) { // held whatever the room says
    ASSERT_TRUE(owner.roster.UpsertGroupChange(
        {.group_id = kGroupId, .change_id = grc::Id(c), .change_json = DumpJson(grc::ToJson(c))}));
  }
  std::set<std::string> settled;
  int folds = 0;
  for (; owner.HoldsFoldable(); ++folds) {
    ASSERT_LT(folds, 5);
    const GroupRosterStatement next = owner.Folds();
    member.Hears(next);
    for (const GroupChange& c : all) { // what a statement holds of a change, it is done with
      if (Settles(next, grc::Id(c), c.base_epoch)) {
        settled.insert(grc::Id(c));
      }
      const bool in_it = c.kind == GroupChangeKind::Add      ? next.Lists(c.member)
                         : c.kind == GroupChangeKind::Remove ? !next.Lists(c.member)
                         : c.kind == GroupChangeKind::Leave
                             ? !next.Lists(c.signer)
                             : c.title == next.title && c.title_version == next.title_version && next.title != "Hikers";
      EXPECT_TRUE(!in_it || settled.contains(grc::Id(c))) << "fold " << folds << " " << grc::KindToString(c.kind);
    }
  }
  EXPECT_EQ(folds, 2);
  EXPECT_EQ(settled.size(), all.size());
  const GroupRosterStatement last = *grs::Held(owner.Metadata());
  ASSERT_EQ(last.links.size(), 1u);
  EXPECT_EQ(last.links[0].uses, 30u) << "each joined once";
  EXPECT_EQ(last.title_version, 6u);
  EXPECT_EQ(last.members.size(), 3u + 30u);
  EXPECT_TRUE(group_picture::Of(last));
  EXPECT_EQ(member.State(), owner.State());
  EXPECT_EQ(member.Title(), owner.Title());
}

TEST_F(GroupChangesHeldTest, ChangesThatSayALaterEpochAreNamedSomeAtATime) {
  Device owner(hikers);
  owner.Hears(hikers.Statement(1, "Hikers", 40));
  std::vector<GroupChangeVerdict> verdicts;
  for (size_t n = 0; n < kMaxFolded + 88; ++n) {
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
