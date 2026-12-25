// Changes made on a later statement than the one a device holds: a group keeps at most kPlacesFromLater of them, beside
// the leaves of whoever is in and one removal of each member the statement lists.
#include "conversation/GroupChangePlaces.h"
#include "delivery/types/MessagingLimits.h"
#include "conversation/GroupRosterSyncCodec.h"
#include "conversation/tests/GroupDeviceTestKit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using test::Device;
using test::Hikers;
using test::kGroupId;
using test::kNowMs;
using test::Person;
namespace grc = group_change;
namespace grs = group_roster_sync;

constexpr uint64_t kFar = 1000;

class GroupLaterStatementTest : public ::testing::Test {
protected:
  static GroupChange On(const uint64_t epoch, const Person& who, GroupChange change, const int n = 0) {
    change.base_epoch = epoch;
    change.at += n;
    return who.Signed(std::move(change));
  }
  grs::ChangeHeld Takes(Device& device, const GroupChange& change) {
    return grs::ReceiveChange(device.roster, change, hikers.book.Lookup(), kNowMs).value().held;
  }
  static std::set<std::string> In(const Device& device) {
    std::set<std::string> in;
    for (const GroupRosterViewMember& m : device.View().members) {
      in.insert(m.identity);
    }
    return in;
  }
  static std::set<std::string> Out(const Device& device) {
    std::set<std::string> out;
    for (const GroupRemovedMember& r : device.View().removed) {
      out.insert(r.identity);
    }
    return out;
  }

  /** Every place for changes from a later statement, by one member: titles, each over the last. */
  void FillLaterPlaces(Device& device, const Person& who) {
    for (uint64_t n = 0; n < kPlacesFromLater; ++n) {
      const GroupChange title =
          On(kFar, who, who.Rename("T" + std::to_string(n), device.Version() + 1), static_cast<int>(n));
      ASSERT_EQ(Takes(device, title), grs::ChangeHeld::Proved) << n;
    }
    ASSERT_EQ(Takes(device, On(kFar, who, who.Rename("One more", device.Version() + 1))), grs::ChangeHeld::Refused);
  }

  Hikers hikers;
  Person& alice = hikers.alice;
  Person& bob = hikers.bob;
  Person& carol = hikers.carol;
  Person& dave = hikers.dave;
  Person& erin = hikers.erin;
  const Person frank{"frank"};
};

TEST_F(GroupLaterStatementTest, OneThatFindsNoPlaceCountsOnceTheCatchUpBringsItsStatement) {
  Device owner(hikers), ahead(hikers), behind(hikers);
  for (Device* d : {&owner, &ahead, &behind}) {
    d->Hears(hikers.Statement(1));
  }
  FillLaterPlaces(behind, dave);
  owner.Hears(erin.Rename("Walkers", 2));
  ahead.Hears(owner.Folds()); // `behind` misses it
  const GroupChange add = On(6, carol, carol.Add(frank.Id()));
  EXPECT_EQ(Takes(ahead, add), grs::ChangeHeld::Proved);
  EXPECT_EQ(Takes(behind, add), grs::ChangeHeld::Refused);
  behind.CatchesUpFrom(ahead, bob, carol);
  EXPECT_TRUE(behind.View().Lists(frank.Id())) << "it is as any other now";
}

TEST_F(GroupLaterStatementTest, ThereAreSixtyFourPlacesAndWhoLeavesStillGoesAtOnce) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  FillLaterPlaces(device, carol);
  EXPECT_EQ(device.HeldCount(), kPlacesFromLater);
  EXPECT_EQ(Takes(device, On(6, carol, carol.Add(frank.Id()))), grs::ChangeHeld::Refused);
  EXPECT_EQ(Takes(device, On(5, carol, carol.Add(frank.Id()))), grs::ChangeHeld::Proved) << "made on this statement";
  EXPECT_EQ(Takes(device, On(6, dave, dave.Leave())), grs::ChangeHeld::Proved);
  EXPECT_EQ(Takes(device, On(6, bob, bob.Remove(erin.Id()))), grs::ChangeHeld::Proved);
  EXPECT_FALSE(device.View().Lists(dave.Id()));
  EXPECT_FALSE(device.View().Lists(erin.Id()));
  const size_t held = device.HeldCount();
  EXPECT_EQ(Takes(device, On(7, bob, bob.Remove(erin.Id()), 1)), grs::ChangeHeld::Refused) << "her place is taken";
  EXPECT_EQ(device.HeldCount(), held);
  const GroupRosterStatement next = device.Folds();
  EXPECT_EQ(device.HeldCount(), 0u);
  EXPECT_EQ(next.folded.size(), held);
}

TEST_F(GroupLaterStatementTest, OneNoFoldSettlesTakesNoPlaceAndTheRestAreGoneWithTheNextFold) {
  Device device(hikers);
  device.Hears(hikers.Statement(3));
  for (const GroupChange& c : {On(6, carol, carol.LinkRevoke("none")), On(6, frank, frank.Leave())}) {
    EXPECT_EQ(Takes(device, c), grs::ChangeHeld::Refused) << grc::KindToString(c.kind);
  }
  for (const GroupChange& c : {On(6, carol, carol.Add(dave.Id())), On(6, bob, bob.Remove(frank.Id())),
                               On(6, carol, carol.Rename("Older", 2))}) { // nothing changes here
    EXPECT_EQ(Takes(device, c), grs::ChangeHeld::Proved) << grc::KindToString(c.kind);
  }
  EXPECT_EQ(device.Folds().folded.size(), 3u);
  EXPECT_EQ(device.HeldCount(), 0u);
}

// Someone brought in since the statement: their device is gone once they left, so their leave never waits for a place.
TEST_F(GroupLaterStatementTest, WhoCameInSinceLeavesAtOnceTooAndARemovalOfThemComesAgain) {
  Device device(hikers), remover(hikers);
  for (Device* d : {&device, &remover}) {
    d->Hears(hikers.Statement(1));
  }
  const Person& gina = test::Named("gina");
  hikers.book.Hold(gina.Card());
  const GroupChange came = On(5, carol, carol.Add(gina.Id()));
  const GroupChange other = On(5, carol, carol.Add(frank.Id()));
  for (Device* d : {&device, &remover}) {
    ASSERT_EQ(Takes(*d, came), grs::ChangeHeld::Proved);
    ASSERT_EQ(Takes(*d, other), grs::ChangeHeld::Proved);
  }
  FillLaterPlaces(device, dave);
  EXPECT_EQ(Takes(device, On(6, gina, gina.Leave({grc::Id(came)}))), grs::ChangeHeld::Proved);
  EXPECT_FALSE(device.View().Lists(gina.Id()));
  EXPECT_EQ(Takes(device, On(7, gina, gina.Leave({grc::Id(came)}), 1)), grs::ChangeHeld::Refused) << "one for each add";

  remover.Hears(remover.Folds()); // the remover's device is a statement ahead: there the removal is as any other
  const GroupChange removal = On(6, bob, bob.Remove(frank.Id(), {grc::Id(other)}));
  ASSERT_EQ(Takes(remover, removal), grs::ChangeHeld::Proved);
  EXPECT_EQ(Takes(device, removal), grs::ChangeHeld::Refused);
  device.CatchesUpFrom(remover, carol, bob);
  EXPECT_FALSE(device.View().Lists(frank.Id())) << "from the remover, with the statement";
}

TEST_F(GroupLaterStatementTest, WhoLeftFirstLeavesAllTheSixtyFourPlaces) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  EXPECT_EQ(Takes(device, On(6, dave, dave.Leave())), grs::ChangeHeld::Proved);
  EXPECT_EQ(Takes(device, On(6, bob, bob.Remove(erin.Id()))), grs::ChangeHeld::Proved);
  FillLaterPlaces(device, carol);
  EXPECT_EQ(device.HeldCount(), kPlacesFromLater + 2);
}

// The room beside the places is a member's, not an ending's: which of two endings of one member came first is nothing.
TEST_F(GroupLaterStatementTest, TwoEndingsOfOneMemberTakeTheSameRoomInEveryOrder) {
  const GroupChange later = On(6, bob, bob.Remove(erin.Id()));
  const GroupChange again = On(7, bob, bob.Remove(erin.Id()), 1);
  const GroupChange current = On(5, bob, bob.Remove(erin.Id()), 2);
  const GroupChange add = On(5, carol, carol.Add(erin.Id()));
  const std::vector<std::vector<GroupChange>> sets{
      {later, current}, {later, current, add}, {later, again, current, add}};
  for (const std::vector<GroupChange>& set : sets) {
    std::vector<size_t> order(set.size());
    std::iota(order.begin(), order.end(), 0);
    std::set<size_t> held;
    do {
      Device device(hikers);
      device.Hears(hikers.Statement(1));
      FillLaterPlaces(device, dave);
      for (const size_t n : order) {
        (void)Takes(device, set[n]);
      }
      EXPECT_TRUE(device.Holds(later) || device.Holds(again));
      EXPECT_TRUE(device.Holds(current));
      held.insert(device.HeldCount());
      EXPECT_EQ(Takes(device, On(kFar, dave, dave.Rename("One more", device.Version() + 1), 99)),
                grs::ChangeHeld::Refused);
    } while (std::next_permutation(order.begin(), order.end()));
    EXPECT_EQ(held, (std::set<size_t>{kPlacesFromLater + (set.size() > 2 ? 3 : 2)}));
  }
}

// More than there are places for: each device holds others of them, and a fold frees the places for the next.
TEST_F(GroupLaterStatementTest, ManyMoreThanThePlacesAreGoneAfterAFoldForEverySixtyFour) {
  Device owner(hikers), first(hikers), second(hikers);
  std::vector<GroupChange> all;
  for (int n = 0; n < 40; ++n) {
    all.push_back(On(kFar, carol, carol.Add("account:claimed-" + std::to_string(n)), n));
  }
  for (int n = 0; n < 160; ++n) {
    all.push_back(On(kFar, carol, carol.Rename("T" + std::to_string(n), 2 + static_cast<uint64_t>(n)), n));
  }
  const auto each = [&](const std::function<void(Device&)>& does) {
    for (Device* d : {&owner, &first, &second}) {
      does(*d);
    }
  };
  each([&](Device& d) { d.Hears(hikers.Statement(1)); });
  std::mt19937 rng(9);
  size_t statements = 0;
  for (bool held = true; held; ++statements) {
    ASSERT_LT(statements, 5u);
    each([&](Device& d) {
      std::shuffle(all.begin(), all.end(), rng);
      for (const GroupChange& c : all) {
        (void)Takes(d, c);
      }
      EXPECT_LE(d.HeldCount(), kPlacesFromLater);
    });
    held = owner.HeldCount() > 0;
    const GroupRosterStatement next = owner.Folds();
    each([&](Device& d) { d.Hears(next); });
  }
  EXPECT_EQ(statements, 200 / kPlacesFromLater + 2) << "a last one with nothing to fold";
  each([&](Device& d) {
    EXPECT_EQ(d.HeldCount(), 0u);
    EXPECT_EQ(d.State(), owner.State());
    EXPECT_EQ(In(d), In(owner));
    EXPECT_EQ(d.Title(), owner.Title());
  });
}

// A store that holds more of them than there are places: the owner folds them all, and a member's go 64 with each fold.
TEST_F(GroupLaterStatementTest, AStoreWithMoreOfThemThanPlacesIsEmptiedAndTakesNewChanges) {
  for (const bool owners : {true, false}) {
    SCOPED_TRACE(owners ? "the owner's" : "a member's");
    Device owner(hikers), member(hikers);
    for (Device* d : {&owner, &member}) {
      d->Hears(hikers.Statement(1));
    }
    Device& full = owners ? owner : member;
    for (int n = 0; n < static_cast<int>(kMaxHeldChanges); ++n) {
      const GroupChange c = n % 2 != 0 ? On(kFar, carol, carol.Rename("T" + std::to_string(n), 2), n)
                                       : On(kFar, bob, bob.Remove("account:nobody-" + std::to_string(n)), n);
      ASSERT_TRUE(full.roster.UpsertGroupChange(
          {.group_id = kGroupId, .change_id = grc::Id(c), .change_json = DumpJson(grc::ToJson(c))}));
    }
    size_t folds = 0;
    for (; owner.HeldCount() + member.HeldCount() > 0 && folds < 20; ++folds) {
      if (!owners) {
        owner.CatchesUpFrom(member, alice, carol);
      }
      member.Hears(owner.Folds());
    }
    EXPECT_EQ(folds, owners ? 1u : kMaxHeldChanges / kPlacesFromLater);
    const uint64_t epoch = full.Metadata().roster_epoch;
    EXPECT_EQ(Takes(full, On(epoch, dave, dave.Add(frank.Id()))), grs::ChangeHeld::Proved);
  }
}

TEST_F(GroupLaterStatementTest, WhoLeavesOrIsRemovedOnALaterStatementIsOutAtOnce) {
  Device behind(hikers);
  behind.Hears(hikers.Statement(1));
  EXPECT_EQ(Takes(behind, On(6, dave, dave.Leave())), grs::ChangeHeld::Proved);
  EXPECT_EQ(Takes(behind, On(6, bob, bob.Remove(erin.Id()))), grs::ChangeHeld::Proved);
  EXPECT_EQ(In(behind), (std::set<std::string>{alice.Id(), bob.Id(), carol.Id()}));
}

TEST_F(GroupLaterStatementTest, AnAddAndALaterLeaveGiveTheSameInEveryOrderAndTogether) {
  const GroupChange add = On(5, carol, carol.Add(frank.Id()));
  const GroupChange out = On(6, bob, bob.Remove(frank.Id(), {grc::Id(add)}));
  const GroupChange title = On(5, dave, dave.Rename("Walkers", 2));
  std::vector<GroupChange> all{add, out, title};
  std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return grc::Id(a) < grc::Id(b); });
  do {
    Device together(hikers);
    together.Hears(hikers.Statement(1));
    ASSERT_TRUE(grs::HoldCarried(together.roster, all, hikers.book.Lookup(), kNowMs));
    together.Recompute();
    EXPECT_FALSE(together.View().Lists(frank.Id()));
    EXPECT_EQ(together.HeldCount(), 3u);

    Device one_by_one(hikers);
    one_by_one.Hears(hikers.Statement(1));
    for (const GroupChange& c : all) {
      (void)Takes(one_by_one, c);
    }
    for (const GroupChange& c : all) {
      (void)Takes(one_by_one, c); // the removal may have come before whom it takes out: again, by catch-up
    }
    EXPECT_EQ(one_by_one.State(), together.State());
    EXPECT_EQ(In(one_by_one), In(together));
  } while (std::next_permutation(all.begin(), all.end(),
                                 [](const auto& a, const auto& b) { return grc::Id(a) < grc::Id(b); }));
}

// Someone added and removed again and again, the removals on a statement to come. They take their places as any change
// does, and one fold leaves none held: also when the last add stands, and none of them takes that person out after it.
TEST_F(GroupLaterStatementTest, ASeriesOfAddsAndLaterRemovalsHasTheSamePlacesAndIsGoneWithAFold) {
  for (const bool ends_in : {false, true}) {
    SCOPED_TRACE(ends_in ? "ends in" : "ends out");
    Device owner(hikers), member(hikers);
    for (Device* d : {&owner, &member}) {
      d->Hears(hikers.Statement(1));
    }
    std::vector<GroupChange> removals;
    std::string before;
    int n = 0;
    for (; n < 40; ++n) {
      const GroupChange add = On(5, bob, bob.Add(frank.Id(), "n" + std::to_string(n), before), n);
      const GroupChange out = On(kFar, bob, bob.Remove(frank.Id(), {grc::Id(add)}), n);
      for (Device* d : {&owner, &member}) {
        ASSERT_EQ(Takes(*d, add), grs::ChangeHeld::Proved);
        ASSERT_EQ(Takes(*d, out), grs::ChangeHeld::Proved);
      }
      removals.push_back(out);
      before = grc::Id(out);
    }
    if (ends_in) {
      for (Device* d : {&owner, &member}) {
        ASSERT_EQ(Takes(*d, On(5, bob, bob.Add(frank.Id(), "last", before), n)), grs::ChangeHeld::Proved);
      }
    }
    ASSERT_EQ(owner.View().Lists(frank.Id()), ends_in);
    const GroupRosterStatement next = owner.Folds();
    EXPECT_EQ(next.Lists(frank.Id()), ends_in);
    member.Hears(next);
    for (Device* d : {&owner, &member}) {
      EXPECT_EQ(d->HeldCount(), 0u);
      for (const GroupChange& out : removals) {
        (void)Takes(*d, out);
      }
      EXPECT_EQ(d->HeldCount(), 0u) << "handed on again";
      EXPECT_EQ(d->View().Lists(frank.Id()), ends_in);
    }
  }
}

// Every kind of change at its most: honest adds and removals, removals and titles from a later statement, members gone.
TEST_F(GroupLaterStatementTest, AFullGroupOfEveryMixFitsAStatementAndIsEmptyAfterOneFold) {
  Device owner(hikers), member(hikers);
  for (Device* d : {&owner, &member}) {
    d->Hears(hikers.Statement(1));
  }
  std::vector<GroupChange> all;
  const auto takes = [&](const GroupChange& change) {
    const bool taken = Takes(owner, change) == grs::ChangeHeld::Proved;
    if (taken) {
      all.push_back(change);
    }
    return taken;
  };
  std::vector<GroupChange> adds;
  for (int n = 0; n < static_cast<int>(kPlacesForAny) - 4; ++n) {
    adds.push_back(On(5, bob, bob.Add("account:passing-" + std::to_string(n)), n));
    ASSERT_TRUE(takes(adds.back()));
  }
  size_t later = 0;
  for (size_t n = 0; n < adds.size(); ++n) {
    const std::vector<std::string> undoes{grc::Id(adds[n])};
    if (takes(On(kFar, bob, bob.Remove(adds[n].member, undoes)))) {
      ++later;
    } else {
      ASSERT_TRUE(takes(On(5, bob, bob.Remove(adds[n].member, undoes)))) << n;
    }
  }
  EXPECT_EQ(later, kPlacesFromLater);
  for (const Person* who : {&carol, &dave, &erin}) {
    EXPECT_TRUE(takes(On(kFar, *who, who->Leave()))) << "beside them";
  }
  std::shuffle(all.begin(), all.end(), std::mt19937(5));
  ASSERT_TRUE(grs::HoldCarried(member.roster, all, hikers.book.Lookup(), kNowMs));
  member.Recompute();
  const GroupRosterStatement next = owner.Folds();
  EXPECT_TRUE(grs::Fits(next));
  member.Hears(next);
  for (Device* d : {&owner, &member}) {
    EXPECT_EQ(d->HeldCount(), 0u);
    ASSERT_TRUE(grs::HoldCarried(d->roster, all, hikers.book.Lookup(), kNowMs));
    d->Recompute();
    EXPECT_EQ(d->HeldCount(), 0u) << "handed on again";
    EXPECT_EQ(In(*d), (std::set<std::string>{alice.Id(), bob.Id()}));
  }
  EXPECT_EQ(Out(owner), Out(member));
}

// The names these take at their most: the places, a leave and a removal for each member, and a leave for each add held. A
// leave makes no removed row, so an add ended by a leave costs a name, and one ended by a removal a row. Either way they
// fit with everything else a statement may have at its most, and beside the largest card a message carries (13 KB).
TEST_F(GroupLaterStatementTest, TheirNamesFitBesideAFullGroup) {
  const std::string id(61, 'a');
  const auto nth = [&id](const size_t n) { return id + std::to_string(100 + n); };
  size_t largest = 0;
  for (const size_t leaves : {size_t{0}, kPlacesForAny / 2, kPlacesForAny}) {
    GroupRosterStatement full = hikers.Statement(1);
    while (full.members.size() < kMaxGroupMembers) {
      full.members.push_back({.identity = "account:" + std::string(43, 'm') + std::to_string(full.members.size()),
                              .joined_at = kNowMs,
                              .added_by = bob.Id()});
    }
    for (const GroupRosterStatementMember& m : full.members) {
      for (size_t n = 0; n < kMaxLiveLinks; ++n) {
        full.links.push_back({.link_id = nth(full.links.size()),
                              .secret_hash = std::string(64, 'a'),
                              .maker = m.identity,
                              .expires_at = kNowMs});
      }
    }
    for (size_t n = 0; n < kPlacesForAny - leaves; ++n) {
      full.removed.push_back({.identity = "account:" + std::string(43, 'r') + std::to_string(n),
                              .removal = nth(n),
                              .removed_by = bob.Id()});
    }
    for (size_t n = 0; n < kPlacesFromLater + 2 * kMaxGroupMembers + leaves; ++n) {
      full.folded.push_back({.id = nth(n), .base_epoch = kFar});
    }
    largest = std::max(largest, group_roster_sync_codec::EncodeStatement(full).size());
  }
  constexpr size_t kExtensionArea = 6 * 1024; // 4 KiB in base64
  constexpr size_t kOneTransfer = 7'500;
  constexpr size_t kLargestCard = 13 * 1024;
  EXPECT_LT(largest + kExtensionArea + kOneTransfer + kLargestCard, delivery::kMaxE2ePlaintextBytes) << largest;
}

// The owner's other device made the statement: a change on it is honest, and this device holds it
// and catches up, as a member's does.
TEST_F(GroupLaterStatementTest, TheOwnersOtherDeviceCatchesUpAsAMemberDoes) {
  Device first(hikers), second(hikers), member(hikers);
  for (Device* d : {&first, &second, &member}) {
    d->Hears(hikers.Statement(1));
  }
  first.Hears(dave.Rename("Walkers", 2));
  member.Hears(first.Folds());
  const GroupChange add = On(6, carol, carol.Add(frank.Id()));
  EXPECT_EQ(Takes(member, add), grs::ChangeHeld::Proved);
  EXPECT_EQ(Takes(second, add), grs::ChangeHeld::Proved);
  second.CatchesUpFrom(member, alice, carol);
  EXPECT_EQ(second.State(), member.State());
  const GroupRosterStatement next = second.Folds();
  EXPECT_TRUE(next.Lists(frank.Id()));
  EXPECT_EQ(next.title, "Walkers");
}

} // namespace
} // namespace pp::conversation
