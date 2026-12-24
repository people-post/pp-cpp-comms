// The group's picture (G024) and slots (G025): the picture's bytes, R7 over the statement and the changes, the owner's fold, and what a
// device keeps, hands on and counts in its changes hash once the owner folded the change.
#include "conversation/GroupPicture.h"
#include "conversation/GroupRosterRules.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/tests/GroupChangeTestKit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <random>
#include <tuple>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using test::kGroupId;
using test::kNowMs;
using test::Named;
using test::Person;
using test::PictureAt;
using test::Row;
using Kind = GroupChangeKind;
using Proof = GroupChangeProof;
using Status = GroupChangeStatus;
namespace grc = group_change;
namespace grs = group_roster_sync;

using group_entries::kPicture;

constexpr size_t kTypeAt = 9;
constexpr size_t kSchemeAt = 10;
constexpr size_t kLengthAt = 43;
constexpr size_t kRelayCountAt = 107;

pp::ExtArea AreaOf(std::vector<uint8_t> value) {
  return pp::ExtArea::FromEntries({{.type = group_entries::kPicture, .value = std::move(value)}}).value();
}

std::vector<uint8_t> SlotValue(const uint64_t version, const std::vector<uint8_t>& rest) {
  std::vector<uint8_t> value;
  for (int shift = 56; shift >= 0; shift -= 8) {
    value.push_back(static_cast<uint8_t>(version >> shift));
  }
  value.insert(value.end(), rest.begin(), rest.end());
  return value;
}

// ---- The entry ----

TEST(GroupPictureEntryTest, ReadsBackWhatItWrote) {
  const GroupPicture picture = PictureAt(3);
  const std::vector<uint8_t> bytes = group_picture::Encode(picture).value();
  EXPECT_EQ(bytes.size(), 140u);
  EXPECT_EQ(bytes[7], 3) << "the version, big-endian";
  EXPECT_EQ(bytes[8], 1);
  EXPECT_EQ(bytes[kTypeAt], 2) << "PNG";
  EXPECT_EQ(bytes[kSchemeAt], 1) << "the blob id's scheme";
  EXPECT_EQ(bytes[kLengthAt + 7], 40);
  EXPECT_EQ(bytes[kRelayCountAt], 1);
  EXPECT_EQ(group_picture::Decode(bytes), picture);

  const GroupPicture cleared{.version = 9};
  EXPECT_EQ(group_picture::Encode(cleared).value(), (std::vector<uint8_t>{0, 0, 0, 0, 0, 0, 0, 9, 0}));
  EXPECT_EQ(group_picture::Decode(group_picture::Encode(cleared).value()), cleared);
}

TEST(GroupPictureEntryTest, AnythingNotExactlySoSaysNothing) {
  const std::vector<uint8_t> good = group_picture::Encode(PictureAt(3)).value();
  for (size_t n = 0; n < good.size(); ++n) {
    EXPECT_FALSE(group_picture::Decode(std::span(good).first(n))) << "cut to " << n;
  }
  const auto changed = [&good](const size_t at, const uint8_t to) {
    std::vector<uint8_t> bytes = good;
    bytes[at] = to;
    return bytes;
  };
  std::vector<uint8_t> longer = good;
  longer.push_back(0);
  EXPECT_FALSE(group_picture::Decode(longer)) << "a byte left over";
  EXPECT_FALSE(group_picture::Decode(changed(8, 2))) << "neither with nor without a picture";
  EXPECT_FALSE(group_picture::Decode(changed(8, 0))) << "no picture, and bytes after it";
  EXPECT_FALSE(group_picture::Decode(changed(kTypeAt, 0)));
  EXPECT_FALSE(group_picture::Decode(changed(kTypeAt, 4)));
  EXPECT_FALSE(group_picture::Decode(changed(kSchemeAt, 0))) << "no blob id";
  EXPECT_TRUE(group_picture::Decode(changed(kSchemeAt, 0xff))) << "a scheme to come still counts";
  EXPECT_FALSE(group_picture::Decode(changed(kRelayCountAt, 2))) << "a relay past the end";

  // The bounds themselves pass; one more does not, and is never written.
  GroupPicture bound = PictureAt(3);
  bound.picture->blob_length = content::kMaxSealedPictureBytes;
  bound.relays = std::vector<RelayId>(4, bound.relays.front()); // not assign: it may not take its own element
  const std::vector<uint8_t> at_bound = group_picture::Encode(bound).value();
  EXPECT_EQ(group_picture::Decode(at_bound), bound);
  std::vector<uint8_t> five = at_bound;
  five[kRelayCountAt] = 5;
  five.insert(five.end(), 32, 7);
  EXPECT_FALSE(group_picture::Decode(five));
  bound.relays.push_back(bound.relays.front());
  EXPECT_FALSE(group_picture::Encode(bound));
  bound.relays.clear();
  bound.picture->blob_length += 1;
  EXPECT_FALSE(group_picture::Encode(bound));
  std::vector<uint8_t> big = good;
  big[kLengthAt + 5] = 2;
  big[kLengthAt + 7] = 1;
  EXPECT_FALSE(group_picture::Decode(big)) << "131073 bytes";
}

// ---- R7 ----

class GroupPictureTest : public ::testing::Test {
protected:
  void SetUp() override {
    for (Person* p : {&alice, &bob, &carol, &dave}) {
      book.Hold(p->Card());
    }
  }

  /** Alice owns, Bob is admin, Carol and Dave are members; the title is "Hikers" at 1. */
  GroupRosterStatement Draft(const uint64_t epoch = 5) const {
    GroupRosterStatement draft;
    draft.group_id = kGroupId;
    draft.roster_epoch = epoch;
    draft.owner_identity = alice.Id();
    draft.members = {Row(alice.Id(), MemberRole::Owner), Row(bob.Id(), MemberRole::Admin), Row(carol.Id()),
                     Row(dave.Id())};
    draft.title = "Hikers";
    draft.title_version = 1;
    return draft;
  }

  GroupRosterView Compute(const GroupRosterStatement& s, const std::vector<GroupChange>& changes) const {
    return ComputeRoster(s, changes, book.Lookup(), kNowMs);
  }

  Person& alice = Named("alice");
  Person& bob = Named("bob");
  Person& carol = Named("carol");
  Person& dave = Named("dave");
  test::CardBook book;
};

TEST_F(GroupPictureTest, TheHighestVersionThenTheHigherRoleThenTheLowerIdCountsAndTheTitleStays) {
  const GroupChange low = alice.SetsPicture(PictureAt(1, 1));
  const GroupChange member = carol.SetsPicture(PictureAt(2, 2));
  const GroupChange admin = bob.SetsPicture(PictureAt(2, 3));
  GroupRosterView view = Compute(Draft(), {low, member, admin});
  EXPECT_EQ(view.Picture(), PictureAt(2, 3)) << "the admin's over the member's at one version";
  EXPECT_EQ(view.EntryChange(kPicture), grc::Id(admin));
  EXPECT_EQ(view.title, "Hikers");
  EXPECT_EQ(view.title_version, 1u);
  EXPECT_EQ(view.Verdict(grc::Id(admin))->status, Status::Superseded) << "as a rename it says nothing new";

  const GroupChange other = dave.SetsPicture(PictureAt(2, 4));
  view = Compute(Draft(), {member, other});
  EXPECT_EQ(view.EntryChange(kPicture), std::min(grc::Id(member), grc::Id(other)));
}

TEST_F(GroupPictureTest, NothingSaysNothingAndTakingItAwayIsAnEntryWithNoBlob) {
  EXPECT_FALSE(Compute(Draft(), {carol.Rename("Climbers", 2)}).Picture());
  GroupRosterStatement s = Draft();
  s.ext = AreaOf(group_picture::Encode(PictureAt(4)).value());
  EXPECT_EQ(Compute(s, {}).Picture(), PictureAt(4));
  EXPECT_EQ(Compute(s, {carol.SetsPicture(PictureAt(4, 9))}).Picture(), PictureAt(4)) << "not above the statement's";
  const GroupRosterView view = Compute(s, {carol.SetsPicture({.version = 5})});
  ASSERT_TRUE(view.Picture());
  EXPECT_FALSE(view.Picture()->picture);
}

TEST_F(GroupPictureTest, AVersionTooFarAboveTheStatementsDoesNotCount) {
  const GroupChange top = carol.SetsPicture(PictureAt(1'000'000));
  EXPECT_EQ(Compute(Draft(), {top}).EntryChange(kPicture), grc::Id(top));
  const GroupChange past = carol.SetsPicture(PictureAt(1'000'001));
  EXPECT_FALSE(Compute(Draft(), {past}).Picture());
  EXPECT_FALSE(Compute(Draft(), {carol.SetsPicture(PictureAt(UINT64_MAX))}).Picture());
  GroupRosterStatement moved = Draft();
  moved.ext = AreaOf(group_picture::Encode(PictureAt(1)).value());
  EXPECT_EQ(Compute(moved, {past}).EntryChange(kPicture), grc::Id(past)) << "the window moves with the statement";
}

TEST_F(GroupPictureTest, ABadEntryIsHeldAndSaysNoPicture) {
  std::vector<uint8_t> bytes = group_picture::Encode(PictureAt(3)).value();
  bytes.push_back(0);
  GroupChange bad = carol.Draft(Kind::Rename);
  bad.title = "Climbers";
  bad.title_version = 2;
  bad.ext = AreaOf(bytes);
  bad = carol.Signed(bad);
  GroupChange leave = dave.Draft(Kind::Leave);
  leave.ext = AreaOf(group_picture::Encode(PictureAt(3)).value());
  leave = dave.Signed(leave);
  const GroupRosterView view = Compute(Draft(), {bad, leave});
  EXPECT_FALSE(view.Picture());
  EXPECT_EQ(view.title, "Climbers") << "the rename counts as it would without the entry";
  EXPECT_FALSE(view.Lists(dave.Id())) << "so does the leave";
  EXPECT_EQ(view.HeldIds().size(), 2u);

  GroupRosterStatement s = Draft();
  s.ext = AreaOf(bytes);
  EXPECT_FALSE(Compute(s, {}).Picture());
  EXPECT_EQ(FoldChanges(s, Compute(s, {bad})).ext, s.ext) << "kept as bytes";
}

TEST_F(GroupPictureTest, TheOwnersFoldSaysItAndCarriesTheOtherEntries) {
  GroupRosterStatement s = Draft();
  s.ext = pp::ExtArea::FromEntries({{.type = 0x0123, .value = {1, 2}}}).value();
  const GroupRosterStatement next = FoldChanges(s, Compute(s, {carol.SetsPicture(PictureAt(1))}));
  EXPECT_EQ(group_picture::Of(next), PictureAt(1));
  ASSERT_TRUE(next.ext.Find(0x0123));
  EXPECT_EQ(next.ext.Find(0x0123)->value, (std::vector<uint8_t>{1, 2}));

  s.ext = pp::ExtArea::FromEntries({{.type = 0x0123, .value = std::vector<uint8_t>(4000)}}).value();
  EXPECT_EQ(FoldChanges(s, Compute(s, {carol.SetsPicture(PictureAt(1))})).ext, s.ext) << "no room: nothing is lost";
}

TEST_F(GroupPictureTest, ADissolvedGroupKeepsItsStatementsPictureWhateverChangesAreHeld) {
  const GroupChange folded = carol.SetsPicture(PictureAt(2, 2));
  const GroupChange under_floor = bob.SetsPicture(PictureAt(3, 3), "Hikers", 1, /*base_epoch=*/2);
  const GroupChange unfolded = alice.SetsPicture(PictureAt(4, 4));
  GroupRosterStatement s = Draft();
  s.change_floor_epoch = 4;
  s.folded = {{.id = grc::Id(folded), .base_epoch = 5}};
  ASSERT_EQ(Compute(s, {folded, under_floor}).EntryChange(kPicture), grc::Id(under_floor))
      << "they count while it lives";
  s.dissolved = true;
  for (const bool stated : {false, true}) {
    s.ext = stated ? AreaOf(group_picture::Encode(PictureAt(1)).value()) : pp::ExtArea{};
    const GroupRosterView view = Compute(s, {folded, under_floor, unfolded});
    EXPECT_EQ(view.Picture(), stated ? std::optional(PictureAt(1)) : std::nullopt);
    EXPECT_TRUE(view.EntryChange(kPicture).empty());
  }
}

/**
 * Random groups and changes, for the picture and three slots at once. A removal and a leave of signers are among them,
 * folded or not, listing their changes in keeps or not; the statement folded some changes, by an app that keeps the
 * entries or one that does not. Checked for each type on its own: what counts is the best of the changes that count,
 * where a change the statement is done with counts exactly when R3 lets the same rename, not yet folded, count, and its
 * signer's role in the statement may change that type; every order gives the same; an owner that folds them changes
 * nothing.
 */
TEST_F(GroupPictureTest, WhatCountsIsAFunctionOfTheStatementAndTheChanges) {
  constexpr uint16_t kTypes[] = {kPicture, 0x0200, 0x0201, 0x0208};
  std::mt19937 rng(20261224);
  const auto pick = [&rng](const int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
  const auto value_of = [](const uint16_t type, const uint64_t version, const uint8_t n) {
    return type == kPicture ? group_picture::Encode(PictureAt(version, n)).value() : SlotValue(version, {n, n});
  };
  const std::vector<Person*> people = {&alice, &bob, &carol, &dave};
  size_t settled_counted = 0;
  size_t kept_counted = 0;
  size_t stopped = 0;
  size_t no_right = 0;
  for (int round = 0; round < 6000; ++round) {
    GroupRosterStatement s = Draft(50);
    s.preset = pick(4) == 0 ? GroupPreset::Managed : GroupPreset::Open;
    s.change_floor_epoch = 18;
    if (pick(3) == 0) {
      s.members.pop_back(); // Dave is out already, his removal folded
    }
    for (const uint16_t type : kTypes) {
      if (pick(3) == 0) {
        s.ext = group_entries::With(s.ext, type, value_of(type, 1 + pick(3), 99)).value();
      }
    }
    std::vector<CheckedGroupChange> all;
    const auto take = [&](GroupChange c) {
      const std::string id = grc::Id(c);
      all.push_back({.change = std::move(c), .id = id, .proof = Proof::Proved, .device_current = pick(8) != 0});
      return id;
    };
    std::vector<std::vector<std::string>> by(people.size());
    for (int i = 0, n = 1 + pick(5); i < n; ++i) {
      const int who = pick(4);
      GroupChange c = people[who]->Draft(Kind::Rename);
      c.base_epoch = pick(3) == 0 ? 10 : 40; // under the floor, or above it
      c.at += i;
      c.title = "Hikers";
      c.title_version = 1 + pick(2);
      for (const uint16_t type : kTypes) {
        if (pick(2) == 0) {
          c.ext = group_entries::With(c.ext, type, value_of(type, 1 + pick(4), static_cast<uint8_t>(i + 1))).value();
        }
      }
      by[who].push_back(take(std::move(c)));
      if (pick(2) == 0) {
        s.folded.push_back({.id = by[who].back(), .base_epoch = 40});
      }
    }
    if (pick(2) == 0) {
      GroupChange remove = people[pick(3)]->Draft(Kind::Remove);
      remove.base_epoch = 40;
      const int target = 1 + pick(3);
      remove.member = people[target]->Id();
      remove.keeps = pick(2) == 0 ? by[target] : std::vector<std::string>{};
      if (remove.member != remove.signer) {
        take(std::move(remove));
      }
    }
    if (pick(2) == 0) {
      const int who = 1 + pick(3);
      GroupChange leave = people[who]->Draft(Kind::Leave);
      leave.base_epoch = 40;
      leave.keeps = pick(2) == 0 ? by[who] : std::vector<std::string>{};
      take(std::move(leave));
    }

    // Which renames R3 lets count, each asked as one not yet folded.
    std::map<std::string, bool> counts;
    for (const CheckedGroupChange& c : all) {
      if (c.change.kind != Kind::Rename) {
        continue;
      }
      GroupRosterStatement before = s;
      std::erase_if(before.folded, [&c](const GroupFoldedChange& f) { return f.id == c.id; });
      std::vector<CheckedGroupChange> changes = all;
      for (CheckedGroupChange& other : changes) {
        if (other.id == c.id) {
          other.change.base_epoch = 40;
        }
      }
      const Status status = ComputeRosterChecked(before, changes, kNowMs).Verdict(c.id)->status;
      counts[c.id] = status == Status::Applied || status == Status::Superseded;
      stopped += !counts[c.id] && Settles(s, c.id, c.change.base_epoch) ? 1 : 0;
    }
    const GroupRosterView view = ComputeRosterChecked(s, all, kNowMs);
    const group_entries::Said stated = group_entries::Of(s);
    for (const uint16_t type : kTypes) {
      const auto had = stated.find(type);
      const uint64_t from = had == stated.end() ? 0 : had->second.version;
      std::optional<GroupEntry> expected = had == stated.end() ? std::nullopt : std::optional(had->second);
      std::string expected_id;
      std::tuple<uint64_t, int> best{0, 0};
      for (const CheckedGroupChange& c : all) {
        const group_entries::Said said = group_entries::Of(c.change);
        const auto one = said.find(type);
        if (one == said.end() || one->second.version <= from || !counts[c.id]) {
          continue;
        }
        const int role = c.change.signer == alice.Id() ? 2 : c.change.signer == bob.Id() ? 1 : 0;
        if (role == 0 && (type == 0x0208 || s.preset == GroupPreset::Managed)) {
          ++no_right;
          continue;
        }
        const std::tuple<uint64_t, int> rank{one->second.version, role};
        if (expected_id.empty() || rank > best || (rank == best && c.id < expected_id)) {
          best = rank;
          expected = one->second;
          expected_id = c.id;
        }
      }
      const auto counted = view.entries.find(type);
      ASSERT_EQ(counted != view.entries.end(), expected.has_value()) << "round " << round << " type " << type;
      if (expected) {
        ASSERT_EQ(counted->second.entry, *expected) << "round " << round << " type " << type;
      }
      ASSERT_EQ(view.EntryChange(type), expected_id) << "round " << round << " type " << type;
      if (!expected_id.empty()) {
        const auto won = std::find_if(all.begin(), all.end(), [&](const auto& c) { return c.id == expected_id; });
        settled_counted += Settles(s, won->id, won->change.base_epoch) ? 1 : 0;
        kept_counted += view.Lists(won->change.signer) ? 0 : 1;
      }
    }

    std::vector<CheckedGroupChange> shuffled = all;
    std::shuffle(shuffled.begin(), shuffled.end(), rng);
    ASSERT_EQ(test::Describe(ComputeRosterChecked(s, shuffled, kNowMs)), test::Describe(view)) << "round " << round;

    const GroupRosterStatement folded = FoldChanges(s, view);
    const GroupRosterView after = ComputeRosterChecked(folded, all, kNowMs);
    ASSERT_EQ(after.entries.size(), view.entries.size()) << "round " << round;
    for (const auto& [type, counted] : view.entries) {
      ASSERT_EQ(after.entries.at(type).entry, counted.entry) << "round " << round;
      ASSERT_TRUE(after.EntryChange(type).empty()) << "round " << round;
    }
  }
  EXPECT_GT(settled_counted, 1000u);
  EXPECT_GT(kept_counted, 300u);
  EXPECT_GT(stopped, 300u);
  EXPECT_GT(no_right, 300u);
}

// ---- Slots (G025) ----

TEST(GroupSlotTest, OnlyAValuesLengthDecidesThatItSaysAVersion) {
  const auto says = [](const uint16_t type, const size_t bytes) {
    GroupRosterStatement s;
    s.ext = pp::ExtArea::FromEntries({{.type = type, .value = std::vector<uint8_t>(bytes, 1)}}).value();
    return group_entries::Of(s).size() == 1;
  };
  EXPECT_FALSE(says(0x0200, 7));
  EXPECT_TRUE(says(0x0200, 8)) << "an empty slot: a version alone";
  EXPECT_TRUE(says(0x0200, 240));
  EXPECT_FALSE(says(0x0200, 241));
  EXPECT_TRUE(says(0x020b, 100)) << "the last one";
  EXPECT_FALSE(says(0x020c, 100));
  EXPECT_FALSE(says(0x01ff, 100));
}

TEST(GroupSlotTest, WhoMayChangeASlotDependsOnItsTypeAlone) {
  for (const GroupPreset preset : {GroupPreset::Open, GroupPreset::Managed}) {
    for (uint16_t type = 0x0200; type <= 0x020b; ++type) {
      const bool open = type < 0x0208 && preset == GroupPreset::Open;
      EXPECT_EQ(group_entries::Allows(type, MemberRole::Member, preset), open) << type;
      EXPECT_TRUE(group_entries::Allows(type, MemberRole::Admin, preset)) << type;
      EXPECT_TRUE(group_entries::Allows(type, MemberRole::Owner, preset)) << type;
    }
  }
}

TEST_F(GroupPictureTest, ADemotedAdminsSlotStopsCountingWithTheStatementThatSaysSo) {
  GroupChange change = bob.Draft(Kind::Rename);
  change.title = "Hikers";
  change.title_version = 1;
  change.ext = group_entries::With({}, 0x0208, SlotValue(1, {7})).value();
  change = bob.Signed(change);
  GroupRosterStatement s = Draft();
  EXPECT_EQ(Compute(s, {change}).EntryChange(0x0208), grc::Id(change));
  s.members[1].role = MemberRole::Member;
  EXPECT_TRUE(Compute(s, {change}).entries.empty());
  s.ext = group_entries::With({}, 0x0208, SlotValue(1, {7})).value();
  EXPECT_EQ(Compute(s, {change}).entries.at(0x0208).entry.value, SlotValue(1, {7})) << "a statement said it already";
}

TEST_F(GroupPictureTest, EverySlotFullAndThePictureFitInOneStatement) {
  GroupRosterStatement s = Draft();
  GroupPicture picture = PictureAt(1);
  picture.relays = std::vector<RelayId>(4, picture.relays.front()); // not assign: it may not take its own element
  GroupChange change = alice.Draft(Kind::Rename);
  change.title = "Hikers";
  change.title_version = 1;
  change.ext = AreaOf(group_picture::Encode(picture).value());
  for (uint16_t type = 0x0200; type <= 0x020b; ++type) {
    change.ext = group_entries::With(change.ext, type, SlotValue(1, std::vector<uint8_t>(232, 1))).value();
  }
  const GroupRosterStatement next = FoldChanges(s, Compute(s, {alice.Signed(change)}));
  EXPECT_EQ(next.ext, change.ext);
  EXPECT_EQ(next.ext.EntriesBytes(), 3194u);

  // With less room, the picture goes in first, and what does not fit stays with its change.
  s.ext = pp::ExtArea::FromEntries({{.type = 0x0123, .value = std::vector<uint8_t>(3600)}}).value();
  const GroupChange held = alice.Signed(change);
  const GroupRosterStatement tight = FoldChanges(s, Compute(s, {held}));
  EXPECT_TRUE(tight.ext.Find(kPicture));
  EXPECT_TRUE(tight.ext.Find(0x0200));
  EXPECT_FALSE(tight.ext.Find(0x0201));
  EXPECT_EQ(Compute(tight, {held}).EntryChange(0x0201), grc::Id(held));
}

// ---- What a device keeps ----

struct Device {
  InMemoryConversationStore threads;
  std::unique_ptr<InMemoryGroupRosterStore> roster;

  Device() {
    EXPECT_TRUE(threads.ListThreads());
    roster = std::make_unique<InMemoryGroupRosterStore>(threads);
  }
};

class GroupPictureDeviceTest : public GroupPictureTest {
protected:
  void Seed(Device& d, const GroupRosterStatement& statement) {
    GroupMetadata metadata;
    metadata.group_id = kGroupId;
    metadata.owner_identity = alice.Id();
    metadata.roster_epoch = statement.roster_epoch;
    ASSERT_TRUE(d.roster->UpsertMetadata(metadata));
    ASSERT_TRUE(*grs::KeepStatement(*d.roster, statement));
    ASSERT_TRUE(grs::ApplyView(*d.roster, kGroupId, book.Lookup(), kNowMs));
  }

  grs::GroupViewApplied Receive(Device& d, const GroupChange& change) {
    auto received = grs::ReceiveChange(*d.roster, change, book.Lookup(), kNowMs);
    EXPECT_TRUE(received) << received.error().message;
    return received ? received->applied : grs::GroupViewApplied{};
  }

  /** The owner's next statement from what its device holds; `keeps_entries`: its app has this version. */
  GroupRosterStatement OwnerFolds(Device& owner, const bool keeps_entries) {
    std::vector<GroupRosterStatementMember> rows;
    const std::vector<GroupRosterMember> members = owner.roster->ListMembers(kGroupId).value();
    for (const GroupRosterMember& m : members) {
      rows.push_back({m.member_identity, m.role, m.joined_at, m.added_by});
    }
    const GroupMetadata metadata = owner.roster->LoadMetadata(kGroupId).value().value();
    GroupRosterStatement draft =
        grs::OwnerDraft(*owner.roster, metadata, rows, {}, {}, alice.Id(), alice.Key(), book.Lookup(), kNowMs);
    if (!keeps_entries) {
      draft.ext = {};
    }
    const GroupRosterStatement next = test::SignedStatement(alice, std::move(draft));
    Take(owner, next);
    return next;
  }

  void Take(Device& d, const GroupRosterStatement& next) {
    auto kept = grs::KeepAndCatchUp(*d.roster, next, book.Lookup(), kNowMs);
    ASSERT_TRUE(kept && *kept) << (kept ? "not newer" : kept.error().message);
    ASSERT_TRUE(grs::ApplyView(*d.roster, kGroupId, book.Lookup(), kNowMs));
  }

  std::optional<GroupPicture> Shown(Device& d) {
    auto view = grs::CurrentView(*d.roster, kGroupId, book.Lookup(), kNowMs);
    return view ? view->Picture() : std::nullopt;
  }

  size_t Held(Device& d) { return d.roster->ListGroupChanges(kGroupId).value().size(); }
  std::string Hash(Device& d) { return grs::CopyState(*d.roster, kGroupId).changes_hash; }
  bool Foldable(Device& d) { return grs::HoldsFoldable(*d.roster, kGroupId, book.Lookup(), kNowMs); }
};

TEST_F(GroupPictureDeviceTest, AnOlderOwnerFoldsTheEntryAwayAndTheDeviceKeepsTheOneChangeOutsideTheHash) {
  Device owner, dave_d, empty;
  const GroupRosterStatement s = test::SignedStatement(alice, Draft());
  for (Device* d : {&owner, &dave_d, &empty}) {
    Seed(*d, s);
  }
  const GroupChange first = carol.SetsPicture(PictureAt(1, 1));
  const GroupChange second = carol.SetsPicture(PictureAt(2, 2));
  for (Device* d : {&owner, &dave_d}) {
    Receive(*d, first);
    Receive(*d, second);
  }
  EXPECT_NE(Hash(dave_d), Hash(empty)) << "not folded: counted, as an older app does";
  const GroupRosterStatement next = OwnerFolds(owner, /*keeps_entries=*/false);
  Take(dave_d, next);
  Take(empty, next);
  EXPECT_EQ(Shown(dave_d), PictureAt(2, 2));
  EXPECT_EQ(Held(dave_d), 1u) << "only the one that counts";
  EXPECT_EQ(Hash(dave_d), Hash(empty)) << "what an older app, which keeps none, has";

  // Handed on: a device that missed it takes it, and one the picture has moved past does not keep it.
  Receive(empty, second);
  EXPECT_EQ(Shown(empty), PictureAt(2, 2));
  Receive(empty, first);
  EXPECT_EQ(Held(empty), 1u);

  // A removal lists only what the statement is not done with, so the picture goes with its setter at once.
  auto removal =
      grs::DraftRemove(*dave_d.roster, kGroupId, alice.Id(), alice.Device().peer_id, carol.Id(), book.Lookup(), kNowMs);
  ASSERT_TRUE(removal) << removal.error().message;
  EXPECT_TRUE(removal->keeps.empty());
  Receive(dave_d, alice.Signed(*removal));
  EXPECT_FALSE(Shown(dave_d));
  EXPECT_EQ(Held(dave_d), 1u) << "the removal alone";
}

// A limit G024 names: a device keeps only the picture that counts, so when that one stops counting it does not go back
// to the one before, which a device that never held the later one still shows.
TEST_F(GroupPictureDeviceTest, UnderAnOlderOwnerAPictureThatStopsCountingLeavesNoneWhereItWasHeld) {
  Device owner, held_both, held_first;
  const GroupRosterStatement s = test::SignedStatement(alice, Draft());
  const GroupChange first = dave.SetsPicture(PictureAt(1, 1));
  const GroupChange second = carol.SetsPicture(PictureAt(2, 2));
  for (Device* d : {&owner, &held_both, &held_first}) {
    Seed(*d, s);
    Receive(*d, first);
  }
  Receive(owner, second);
  Receive(held_both, second);
  const GroupRosterStatement next = OwnerFolds(owner, /*keeps_entries=*/false);
  Take(held_both, next);
  Take(held_first, next);
  EXPECT_EQ(Shown(held_both), PictureAt(2, 2));
  EXPECT_EQ(Shown(held_first), PictureAt(1, 1));
  const GroupChange leave = carol.Leave();
  Receive(held_both, leave);
  Receive(held_first, leave);
  EXPECT_FALSE(Shown(held_both));
  EXPECT_EQ(Shown(held_first), PictureAt(1, 1));
  EXPECT_EQ(Hash(held_both), Hash(held_first)) << "no catch-up tells them apart";
  const GroupChange third = dave.SetsPicture(PictureAt(2, 3));
  Receive(held_both, third);
  Receive(held_first, third);
  EXPECT_EQ(Shown(held_both), Shown(held_first)) << "the next picture ends it";
}

TEST_F(GroupPictureDeviceTest, AnOwnerOnThisVersionFoldsItInAndNobodyKeepsTheChange) {
  Device owner, dave_d;
  const GroupRosterStatement s = test::SignedStatement(alice, Draft());
  Seed(owner, s);
  Seed(dave_d, s);
  const GroupChange change = carol.SetsPicture(PictureAt(1));
  Receive(owner, change);
  Receive(dave_d, change);
  // An older app folded it first; the same owner's app, updated, still has something to say.
  Take(dave_d, OwnerFolds(owner, /*keeps_entries=*/false));
  EXPECT_TRUE(Foldable(owner));
  Take(dave_d, OwnerFolds(owner, /*keeps_entries=*/true));
  EXPECT_FALSE(Foldable(owner)) << "said once";
  for (Device* d : {&owner, &dave_d}) {
    EXPECT_EQ(Shown(*d), PictureAt(1));
    EXPECT_EQ(Held(*d), 0u);
  }
  Receive(dave_d, carol.Leave());
  EXPECT_EQ(Shown(dave_d), PictureAt(1)) << "in the statement, it outlives its setter";
}

TEST_F(GroupPictureDeviceTest, ASlotsChangeIsKeptAfterAnOlderFoldFoldedByThisOneAndWritesNoLine) {
  Device owner, dave_d;
  GroupRosterStatement draft = Draft();
  draft.title_version = 0; // never renamed: the change wins as a rename
  const GroupRosterStatement s = test::SignedStatement(alice, draft);
  for (Device* d : {&owner, &dave_d}) {
    Seed(*d, s);
    GroupMetadata metadata = d->roster->LoadMetadata(kGroupId).value().value();
    metadata.title = "Hikers";
    ASSERT_TRUE(d->roster->UpsertMetadata(metadata));
  }
  GroupChange change = carol.Draft(Kind::Rename);
  change.title = "Hikers";
  change.title_version = 1;
  change.ext = group_entries::With({}, 0x0203, SlotValue(1, {0xca, 0xfe})).value();
  change = carol.Signed(change);
  Receive(owner, change);
  const grs::GroupViewApplied applied = Receive(dave_d, change);
  EXPECT_TRUE(applied.newly_applied.empty());
  EXPECT_FALSE(applied.picture_change);
  Take(dave_d, OwnerFolds(owner, /*keeps_entries=*/false));
  EXPECT_EQ(Held(dave_d), 1u);
  EXPECT_TRUE(Foldable(owner));
  const GroupRosterStatement next = OwnerFolds(owner, /*keeps_entries=*/true);
  EXPECT_EQ(next.ext, change.ext) << "with its bytes, whatever they mean";
  Take(dave_d, next);
  EXPECT_EQ(Held(dave_d), 0u);
}

TEST_F(GroupPictureDeviceTest, ANewPictureIsToldOnce) {
  Device dave_d;
  Seed(dave_d, test::SignedStatement(alice, Draft()));
  const GroupChange change = carol.SetsPicture(PictureAt(1));
  const grs::GroupViewApplied applied = Receive(dave_d, change);
  ASSERT_TRUE(applied.picture_change);
  EXPECT_EQ(applied.picture_change->signer, carol.Id());
  EXPECT_TRUE(applied.newly_applied.empty()) << "no line about the title";
  EXPECT_FALSE(Receive(dave_d, change).picture_change);
}

TEST_F(GroupPictureDeviceTest, InAGroupNeverRenamedThePictureIsNoNewsOfTheTitle) {
  Device dave_d;
  GroupRosterStatement draft = Draft();
  draft.title_version = 0;
  Seed(dave_d, test::SignedStatement(alice, draft));
  GroupMetadata metadata = dave_d.roster->LoadMetadata(kGroupId).value().value();
  metadata.title = "Hikers";
  ASSERT_TRUE(dave_d.roster->UpsertMetadata(metadata));
  const GroupChange change = carol.SetsPicture(PictureAt(1));
  const grs::GroupViewApplied applied = Receive(dave_d, change);
  EXPECT_EQ(applied.view->Verdict(grc::Id(change))->status, Status::Applied) << "as an older app judges it";
  EXPECT_TRUE(applied.picture_change);
  EXPECT_TRUE(applied.newly_applied.empty());
  EXPECT_FALSE(applied.new_title);
}

TEST_F(GroupPictureDeviceTest, ADraftRepeatsTheStatementsTitleAndGoesOneAboveWhatCounts) {
  Device d;
  Seed(d, test::SignedStatement(alice, Draft()));
  GroupMetadata metadata = d.roster->LoadMetadata(kGroupId).value().value();
  metadata.title = "Climbers"; // the owner's rename came as a message: newer than its statement
  metadata.title_version = 2;
  ASSERT_TRUE(d.roster->UpsertMetadata(metadata));
  const auto draft = [&](const Person& who, const GroupPicture& says) {
    return grs::DraftPicture(*d.roster, kGroupId, who.Id(), who.Device().peer_id, says.picture, says.relays,
                             book.Lookup(), kNowMs);
  };
  auto first = draft(carol, PictureAt(1, 1));
  ASSERT_TRUE(first) << first.error().message;
  EXPECT_EQ(first->title, "Hikers");
  EXPECT_EQ(first->title_version, 1u);
  EXPECT_EQ(group_picture::Of(*first), PictureAt(1, 1));
  Receive(d, carol.Signed(*first));
  EXPECT_EQ(d.roster->LoadMetadata(kGroupId).value()->title, "Climbers");

  auto away = draft(dave, {});
  ASSERT_TRUE(away) << away.error().message;
  EXPECT_EQ(group_picture::Of(*away), (GroupPicture{.version = 2}));
  Receive(d, dave.Signed(*away));
  EXPECT_FALSE(Shown(d)->picture);
}

TEST_F(GroupPictureDeviceTest, ADraftInAGroupNeverRenamedSaysTheTitleHeldHereAtOne) {
  Device d;
  GroupRosterStatement draft = Draft();
  draft.title_version = 0;
  Seed(d, test::SignedStatement(alice, draft));
  GroupMetadata metadata = d.roster->LoadMetadata(kGroupId).value().value();
  metadata.title = "Climbers";
  metadata.title_version = 3;
  ASSERT_TRUE(d.roster->UpsertMetadata(metadata));
  auto change = grs::DraftPicture(*d.roster, kGroupId, carol.Id(), carol.Device().peer_id, PictureAt(1).picture, {},
                                  book.Lookup(), kNowMs);
  ASSERT_TRUE(change) << change.error().message;
  EXPECT_EQ(change->title, "Climbers");
  EXPECT_EQ(change->title_version, 1u);
}

TEST_F(GroupPictureDeviceTest, InAGroupNeverRenamedAPictureThatTiesWithTheFirstRenameKeepsItsTitle) {
  Device d;
  GroupRosterStatement draft = Draft();
  draft.title_version = 0;
  Seed(d, test::SignedStatement(alice, draft));
  const GroupChange rename = carol.Rename("Climbers", 1);
  Receive(d, rename);
  auto change = grs::DraftPicture(*d.roster, kGroupId, alice.Id(), alice.Device().peer_id, PictureAt(1).picture, {},
                                  book.Lookup(), kNowMs);
  ASSERT_TRUE(change) << change.error().message;
  const GroupChange picture = alice.Signed(*change);
  const grs::GroupViewApplied applied = Receive(d, picture);
  ASSERT_TRUE(applied.view);
  EXPECT_EQ(applied.view->Verdict(grc::Id(picture))->status, Status::Applied) << "the owner's wins the tie at 1";
  EXPECT_EQ(applied.view->Verdict(grc::Id(rename))->status, Status::Superseded);
  EXPECT_EQ(applied.view->title, "Climbers");
  EXPECT_EQ(d.roster->LoadMetadata(kGroupId).value()->title, "Climbers");
  EXPECT_EQ(applied.view->EntryChange(kPicture), grc::Id(picture));
}

TEST_F(GroupPictureDeviceTest, ADraftNobodyWouldCountIsRefusedAndAHigherRoleTakesTheTopBack) {
  Device d;
  Seed(d, test::SignedStatement(alice, Draft()));
  Receive(d, bob.SetsPicture(PictureAt(group_entries::kMaxVersionStep, 1)));
  const auto draft = [&](const Person& who) {
    return grs::DraftPicture(*d.roster, kGroupId, who.Id(), who.Device().peer_id, PictureAt(1, 2).picture, {},
                             book.Lookup(), kNowMs);
  };
  auto member = draft(carol);
  ASSERT_FALSE(member);
  EXPECT_EQ(member.error().message, kGroupPictureNotSetError);
  auto owner = draft(alice);
  ASSERT_TRUE(owner) << owner.error().message;
  EXPECT_EQ(group_picture::Of(*owner)->version, group_entries::kMaxVersionStep);

  GroupRosterStatement managed = Draft(6);
  managed.preset = GroupPreset::Managed;
  Take(d, test::SignedStatement(alice, managed));
  EXPECT_EQ(draft(carol).error().message, kGroupRenameNotAllowedError);
}

// A fold records a base epoch to come as the statement's own, so the floor passes that record before it passes the
// change: the change is then held as any unfolded one, on every app, and the next fold settles it again.
TEST_F(GroupPictureDeviceTest, AChangeWithABaseEpochToComeStaysOnePicture) {
  Device owner, dave_d;
  const GroupRosterStatement s = test::SignedStatement(alice, Draft());
  Seed(owner, s);
  Seed(dave_d, s);
  const GroupChange change = carol.SetsPicture(PictureAt(1), "Hikers", 1, /*base_epoch=*/1'000'000);
  Receive(dave_d, change);
  GroupRosterStatement next = Draft(6);
  next.folded = {{.id = grc::Id(change), .base_epoch = 5}};
  Take(dave_d, test::SignedStatement(alice, next));
  EXPECT_EQ(Shown(dave_d), PictureAt(1));
  EXPECT_EQ(Hash(dave_d), Hash(owner));
  next = Draft(40);
  next.change_floor_epoch = 8; // the record is trimmed
  Take(dave_d, test::SignedStatement(alice, next));
  EXPECT_EQ(Shown(dave_d), PictureAt(1));
  EXPECT_NE(Hash(dave_d), Hash(owner)) << "unfolded again: a catch-up hands it on";
  Receive(owner, change);
  EXPECT_EQ(Hash(dave_d), Hash(owner));
  next.roster_epoch = 41;
  next.folded = {{.id = grc::Id(change), .base_epoch = 40}};
  Take(dave_d, test::SignedStatement(alice, next));
  EXPECT_EQ(Held(dave_d), 1u);
  EXPECT_EQ(Shown(dave_d), PictureAt(1));
}

} // namespace
} // namespace pp::conversation
