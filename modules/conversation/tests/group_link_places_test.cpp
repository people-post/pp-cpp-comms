// A member has at most kMaxLiveLinks live links in a group: which count, what frees a place, how long one lasts, and
// what the owner's next statement leaves out when it would not fit a message.
#include "conversation/GroupChangePlaces.h"
#include "conversation/tests/GroupDeviceTestKit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <map>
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

class GroupLinkPlacesTest : public ::testing::Test {
protected:
  using Ids = std::set<std::string>;

  static Ids Live(const Device& device) {
    Ids ids;
    for (const GroupInviteLink& link : device.View().links) {
      ids.insert(link.link_id);
    }
    return ids;
  }
  static size_t MostOfAMaker(const Device& device) {
    std::map<std::string, size_t> of;
    size_t most = 0;
    for (const GroupInviteLink& link : device.View().links) {
      most = std::max(most, ++of[link.maker]);
    }
    return most;
  }
  static GroupChange At(const Person& who, GroupChange change, const uint64_t epoch, const int n) {
    change.base_epoch = epoch;
    change.at += n;
    return who.Signed(std::move(change));
  }
  static GroupInviteLink Stated(const std::string& id, const Person& maker, const int64_t expires_at) {
    return {.link_id = id, .secret_hash = std::string(64, 'a'), .maker = maker.Id(), .expires_at = expires_at};
  }
  Roe<GroupChange> Drafts(Device& device, const Person& who, const std::string& id) {
    return grs::DraftLinkAdd(device.roster, kGroupId, who.Id(), who.Device().peer_id, id, "hash", kNowMs + 1000, 0,
                             hikers.book.Lookup(), kNowMs);
  }

  Hikers hikers;
  Person& alice = hikers.alice;
  Person& bob = hikers.bob;
  Person& carol = hikers.carol;
  Person& dave = hikers.dave;
};

TEST_F(GroupLinkPlacesTest, AMakersThirdLinkDoesNotCountUntilOneIsRevoked) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  std::vector<GroupChange> adds;
  for (const char* id : {"l1", "l2", "l3"}) {
    adds.push_back(carol.LinkAdd(id));
  }
  std::sort(adds.begin(), adds.end(),
            [](const GroupChange& a, const GroupChange& b) { return grc::Id(a) < grc::Id(b); });
  device.Hears(dave.LinkAdd("daves"));
  for (const GroupChange& add : {adds[2], adds[0], adds[1]}) {
    device.Hears(add);
  }
  EXPECT_EQ(Live(device), (Ids{adds[0].link_id, adds[1].link_id, "daves"})) << "by change id, each maker alone";
  EXPECT_EQ(device.Reason(adds[2]), GroupChangeReason::TooManyLinks);
  const GroupRosterView view = device.View();
  const GroupEndedLink* ended = view.EndedLink(adds[2].link_id);
  ASSERT_NE(ended, nullptr);
  EXPECT_EQ(ended->end, GroupLinkEnd::TooMany);
  device.Hears(carol.LinkRevoke(adds[0].link_id));
  EXPECT_EQ(Live(device), (Ids{adds[1].link_id, adds[2].link_id, "daves"})) << "at once, before any fold";
}

TEST_F(GroupLinkPlacesTest, TheStatementsLinksComeFirstAndNoneOfThemIsDropped) {
  GroupRosterStatement before = hikers.Statement(1); // three of Carol's, by an owner that knows no most
  before.links = {Stated("s1", carol, kNowMs + 1000), Stated("s2", carol, kNowMs + 2000),
                  Stated("s3", carol, kNowMs + 3000)};
  Device device(hikers);
  device.Hears(test::SignedStatement(alice, before));
  device.Hears(carol.LinkAdd("new"));
  device.Hears(carol.LinkRevoke("s1"));
  EXPECT_EQ(Live(device), (Ids{"s2", "s3"})) << "two are left: a new one has no place yet";
  const GroupRosterStatement next = device.Folds();
  EXPECT_EQ(next.links.size(), 2u);
  EXPECT_EQ(Live(device), (Ids{"s2", "s3"}));
  EXPECT_FALSE(device.HoldsFoldable()) << "the one with no place is settled";
}

TEST_F(GroupLinkPlacesTest, AnExpiredLinkHoldsItsPlaceUntilItIsRevokedOrFoldedAway) {
  GroupRosterStatement start = hikers.Statement(1);
  start.links = {Stated("old1", carol, kNowMs - 2), Stated("old2", carol, kNowMs - 1)};
  Device device(hikers);
  Device folded(hikers);
  for (Device* d : {&device, &folded}) {
    d->Hears(test::SignedStatement(alice, start));
  }
  const GroupChange add = carol.LinkAdd("new");
  device.Hears(add);
  EXPECT_TRUE(Live(device).empty());
  device.Hears(carol.LinkRevoke("old1"));
  EXPECT_EQ(Live(device), Ids{"new"});
  folded.Hears(dave.Rename("Walkers", 2));
  EXPECT_TRUE(folded.Folds().links.empty()) << "the owner's fold leaves expired ones out";
  folded.Hears(add);
  EXPECT_EQ(Live(folded), Ids{"new"});
}

constexpr int64_t kDay = 24LL * 60 * 60 * 1000;
constexpr int64_t kSkew = 5LL * 60 * 1000;
constexpr int64_t kMostStated = std::numeric_limits<int64_t>::max();
/** A link taken at kNowMs ends here at the latest. */
constexpr int64_t kLast = kNowMs + 7 * kDay + kSkew;

TEST_F(GroupLinkPlacesTest, ALinkLastsAWeekAtMostFromWhenItsChangeFirstCame) {
  for (const int64_t stated : {kNowMs + 1, kLast, kLast + 1, kMostStated}) {
    SCOPED_TRACE(stated);
    Device device(hikers);
    device.Hears(hikers.Statement(1));
    const GroupChange add = carol.LinkAdd("l", stated);
    device.Hears(add);
    const int64_t end = std::min(stated, kLast);
    device.now = end - 1;
    GroupChange again = add; // the same change, with its signer's card
    again.signer_card = carol.Card();
    device.Hears(again);
    ASSERT_EQ(Live(device), Ids{"l"});
    EXPECT_EQ(device.View().links[0].expires_at, end);
    device.now = end;
    const GroupRosterView view = device.View();
    EXPECT_TRUE(view.links.empty());
    ASSERT_NE(view.EndedLink("l"), nullptr);
    EXPECT_EQ(view.EndedLink("l")->end, GroupLinkEnd::Expired);
  }
}

TEST_F(GroupLinkPlacesTest, TheOwnersStatementSaysTheEndALinkIsHeldTo) {
  GroupRosterStatement start = hikers.Statement(1);
  start.links = {Stated("far", dave, kMostStated), Stated("near", dave, kNowMs + 1000)};
  Device owner(hikers);
  Device member(hikers);
  for (Device* d : {&owner, &member}) {
    d->Hears(test::SignedStatement(alice, start));
  }
  owner.Hears(carol.LinkAdd("new", kMostStated));
  const auto end_of = [](const GroupRosterStatement& s, const std::string& id) {
    const auto link = std::find_if(s.links.begin(), s.links.end(), [&](const auto& l) { return l.link_id == id; });
    return link == s.links.end() ? int64_t{0} : link->expires_at;
  };
  const GroupRosterStatement first = owner.Folds();
  EXPECT_EQ(end_of(first, "far"), kLast);
  EXPECT_EQ(end_of(first, "near"), kNowMs + 1000);
  EXPECT_EQ(end_of(first, "new"), kLast);

  owner.now = kNowMs + 3 * kDay; // a later fold moves no end
  owner.Hears(hikers.erin.LinkAdd("later", kMostStated));
  owner.now += kDay;
  const GroupRosterStatement second = owner.Folds();
  EXPECT_EQ(end_of(second, "far"), kLast);
  EXPECT_EQ(end_of(second, "near"), 0) << "over: left out";
  EXPECT_EQ(end_of(second, "new"), kLast);
  EXPECT_EQ(end_of(second, "later"), kLast + 3 * kDay) << "from when its change came, not from the fold";

  member.Hears(second);
  member.now = kLast - 1;
  EXPECT_EQ(Live(member), (Ids{"far", "new", "later"}));
  member.now = kLast;
  EXPECT_EQ(Live(member), Ids{"later"});
}

TEST_F(GroupLinkPlacesTest, AnEndOfNothingOrLessIsNoEndToCome) {
  for (const int64_t stated : {std::numeric_limits<int64_t>::min(), int64_t{-1}, int64_t{0}}) {
    SCOPED_TRACE(stated);
    Device device(hikers);
    device.Hears(hikers.Statement(1));
    GroupChange add = carol.LinkAdd("l");
    add.expires_at = stated;
    EXPECT_FALSE(grc::CheckShape(add)) << "not a change at all";
    GroupRosterStatement with = hikers.Statement(1);
    with.links = {Stated("s", carol, stated)};
    const GroupRosterView view = ComputeRoster(with, {add}, hikers.book.Lookup(), kNowMs);
    EXPECT_TRUE(view.links.empty());
    ASSERT_NE(view.EndedLink("s"), nullptr);
    EXPECT_EQ(view.EndedLink("s")->end, GroupLinkEnd::Expired);
    EXPECT_EQ(view.EndedLink("l"), nullptr);
  }
}

TEST_F(GroupLinkPlacesTest, AClockSetBackGivesALinkNoLongerLife) {
  GroupChange add = carol.LinkAdd("l", kMostStated);
  EXPECT_EQ(grc::LinkEnd(add, kNowMs), kLast) << "not held yet: from now";
  add.taken_at = kNowMs;
  EXPECT_EQ(grc::LinkEnd(add, kNowMs + kDay), kLast);
  EXPECT_EQ(grc::LinkEnd(add, kNowMs - kDay), kLast - kDay);
}

TEST_F(GroupLinkPlacesTest, ARevokeOfALinkWithNoPlaceIsSettledToo) {
  Device device(hikers);
  device.Hears(hikers.Statement(1));
  std::vector<GroupChange> adds;
  for (int n = 0; n < 4; ++n) {
    adds.push_back(carol.LinkAdd("l" + std::to_string(n)));
    device.Hears(adds.back());
  }
  for (const GroupChange& add : adds) {
    device.Hears(bob.LinkRevoke(add.link_id));
  }
  EXPECT_TRUE(Live(device).empty());
  (void)device.Folds();
  EXPECT_EQ(device.HeldCount(), 0u);
}

TEST_F(GroupLinkPlacesTest, DevicesAgreeInAnyOrderAfterFoldsAndWhenAllComesAgain) {
  for (int seed = 0; seed < 25; ++seed) {
    std::mt19937 random(static_cast<unsigned>(seed));
    const auto pick = [&random](const size_t below) { return static_cast<size_t>(random() % below); };
    Device owner(hikers);
    Device member(hikers);
    Device other(hikers);
    const std::vector<Device*> devices = {&owner, &member, &other};
    for (Device* d : devices) {
      d->Hears(hikers.Statement(1));
    }
    const std::vector<const Person*> makers = {&carol, &dave, &hikers.erin};
    std::vector<std::pair<std::string, const Person*>> made;
    std::vector<GroupChange> all;
    int n = 0;
    for (int round = 0; round < 3; ++round) {
      const uint64_t epoch = owner.Metadata().roster_epoch;
      std::vector<GroupChange> batch;
      for (int k = 0; k < 9; ++k, ++n) {
        const Person& who = *makers[pick(makers.size())];
        if (made.empty() || pick(3) > 0) {
          const std::string id = "L" + std::to_string(n);
          batch.push_back(At(who, who.LinkAdd(id), epoch, n));
          made.emplace_back(id, &who);
        } else {
          const auto& [id, maker] = made[pick(made.size())];
          const Person& by = pick(4) > 0 ? *maker : bob;
          batch.push_back(At(by, by.LinkRevoke(id), epoch, n));
        }
      }
      all.insert(all.end(), batch.begin(), batch.end());
      std::vector<GroupChange> late;
      for (const GroupChange& c : batch) {
        member.Hears(c);
        if (pick(5) == 0) {
          late.push_back(c); // the owner folds without it
        } else {
          owner.Hears(c);
        }
      }
      std::shuffle(batch.begin(), batch.end(), random);
      for (const GroupChange& c : batch) {
        other.Hears(c);
      }
      ASSERT_EQ(Live(member), Live(other)) << seed;
      ASSERT_LE(MostOfAMaker(member), kMaxLiveLinks) << seed;
      const GroupRosterStatement next = owner.Folds();
      member.Hears(next);
      other.Hears(next);
      for (const GroupChange& c : late) {
        owner.Hears(c);
      }
      ASSERT_EQ(Live(owner), Live(member)) << seed;
      for (const GroupChange& c : all) {
        owner.Hears(c);
        other.Hears(c);
      }
      ASSERT_EQ(Live(owner), Live(member)) << seed;
      ASSERT_EQ(Live(other), Live(member)) << seed;
    }
  }
}

// The stated limit: the owner has a link before the revoke that made room for it.
TEST_F(GroupLinkPlacesTest, ALinkTheOwnerSettledBeforeItsPlaceWasFreeEndsAlikeEverywhere) {
  GroupRosterStatement start = hikers.Statement(1);
  start.links = {Stated("s1", carol, kNowMs + 1000), Stated("s2", carol, kNowMs + 1000)};
  Device owner(hikers);
  Device maker(hikers);
  for (Device* d : {&owner, &maker}) {
    d->Hears(test::SignedStatement(alice, start));
  }
  const GroupChange revoke = bob.LinkRevoke("s1");
  const GroupChange add = carol.LinkAdd("new");
  maker.Hears(revoke);
  maker.Hears(add);
  EXPECT_EQ(Live(maker), (Ids{"new", "s2"}));
  owner.Hears(add);
  maker.Hears(owner.Folds());
  owner.Hears(revoke);
  for (Device* d : {&owner, &maker}) {
    EXPECT_EQ(Live(*d), Ids{"s2"}) << "its maker's device no longer lists it";
  }
}

TEST_F(GroupLinkPlacesTest, OurAppMakesNoThirdNorOneInAPlaceSomeoneElseFreed) {
  GroupRosterStatement start = hikers.Statement(1);
  start.links = {Stated("s1", carol, kNowMs + 1000), Stated("s2", carol, kNowMs + 1000)};
  Device device(hikers);
  device.Hears(test::SignedStatement(alice, start));
  EXPECT_EQ(Drafts(device, carol, "new").error().message, kGroupLinksAtMostError);
  EXPECT_TRUE(Drafts(device, dave, "daves"));

  device.Hears(bob.LinkRevoke("s1"));
  EXPECT_EQ(Drafts(device, carol, "new").error().message, kGroupLinkPlaceSoonError);
  (void)device.Folds();
  EXPECT_TRUE(Drafts(device, carol, "new")) << "the owner's statement no longer lists it";

  device.Hears(carol.LinkAdd("s3"));
  EXPECT_EQ(Drafts(device, carol, "new").error().message, kGroupLinksAtMostError);
  device.Hears(carol.LinkRevoke("s2"));
  EXPECT_TRUE(Drafts(device, carol, "new")) << "her own revoke goes out before it";
}

TEST_F(GroupLinkPlacesTest, OnlyAStatementTooLargeLeavesLinksOutAndNoMoreThanItTakes) {
  GroupRosterStatement start = hikers.Statement(1);
  for (int n = 0; n < 300; ++n) {
    start.links.push_back(Stated("c" + std::to_string(1000 + n), carol, kNowMs + 1000 + n));
  }
  start.links.push_back(Stated("d1", dave, kNowMs + 1));
  start.links.push_back(Stated("d2", dave, kNowMs + 2));
  Device device(hikers);
  device.Hears(test::SignedStatement(alice, start));
  device.Hears(dave.Rename("Walkers", 2));
  EXPECT_EQ(device.Folds().links.size(), 302u) << "it fits";

  for (int n = 300; n < 700; ++n) {
    start.links.push_back(Stated("c" + std::to_string(1000 + n), carol, kNowMs + 1000 + n));
  }
  Device full(hikers);
  full.Hears(test::SignedStatement(alice, start));
  full.Hears(dave.Rename("Walkers", 2));
  grs::OwnerDraftLeftOut left_out;
  const GroupRosterStatement next = full.Folds(&left_out);
  EXPECT_TRUE(grs::Fits(next));
  EXPECT_EQ(left_out.links_for_room, 702u - next.links.size());
  EXPECT_EQ(left_out.past_bounds, 0u);
  EXPECT_LT(next.links.size(), 702u);
  EXPECT_GT(next.links.size(), 350u);
  Ids kept;
  for (const GroupInviteLink& link : next.links) {
    kept.insert(link.link_id);
  }
  EXPECT_TRUE(kept.contains("d1") && kept.contains("d2")) << "of who has no more than the most, none";
  EXPECT_TRUE(kept.contains("c1699")) << "the last to expire";
  EXPECT_FALSE(kept.contains("c1000")) << "the first to";
  GroupRosterStatement one_more = next;
  one_more.links.push_back(Stated("c1000", carol, kNowMs + 1000));
  EXPECT_FALSE(grs::Fits(one_more)) << "no more than it takes";
}

} // namespace
} // namespace pp::conversation
