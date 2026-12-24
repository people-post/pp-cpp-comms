// Which title counts (R4, GroupTitle): one within reach of the latest statement's version, wherever it was said; and
// the owner's statement starts the version over when it has no room left.
#include "conversation/GroupTitle.h"
#include "conversation/GroupMembershipApply.h"
#include "conversation/GroupRosterSync.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "conversation/tests/GroupChangeTestKit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <random>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using group_title::kLastVersion;
using group_title::kLastWithRoom;
using group_title::kMaxVersionStep;
using group_title::StartOver;
using test::kGroupId;
using test::kNowMs;
using test::Named;
using test::Person;
using test::Row;
namespace grc = group_change;
namespace grs = group_roster_sync;

/** Alice owns; Bob is an admin; Carol, Dave and Erin are members. */
struct Hikers {
  Hikers() {
    for (Person* p : {&alice, &bob, &carol, &dave, &erin}) {
      book.Hold(p->Card());
    }
  }

  GroupRosterStatement Statement(const uint64_t title_version, const std::string& title = "Hikers",
                                 const uint64_t epoch = 5) {
    GroupRosterStatement s;
    s.roster_epoch = epoch;
    s.title = title;
    s.title_version = title_version;
    s.members = {Row(alice.Id(), MemberRole::Owner), Row(bob.Id(), MemberRole::Admin), Row(carol.Id()), Row(dave.Id()),
                 Row(erin.Id())};
    return test::SignedStatement(alice, s);
  }

  Person& alice = Named("alice");
  Person& bob = Named("bob");
  Person& carol = Named("carol");
  Person& dave = Named("dave");
  Person& erin = Named("erin");
  test::CardBook book;
};

/** One member's device: its roster, and what reaches it. */
class Device {
public:
  explicit Device(Hikers& hikers) : hikers_(hikers) {
    EXPECT_TRUE(threads_.ListThreads());
    GroupMetadata metadata;
    metadata.group_id = kGroupId;
    metadata.owner_identity = hikers.alice.Id();
    EXPECT_TRUE(roster.UpsertMetadata(metadata));
  }

  void Hears(const GroupRosterStatement& statement) {
    EXPECT_TRUE(grs::KeepAndCatchUp(roster, statement, Cards(), kNowMs));
  }
  void Hears(const GroupChange& change) { EXPECT_TRUE(grs::ReceiveChange(roster, change, Cards(), kNowMs)); }
  /** The owner's `group_renamed`; whether it was taken. */
  bool Hears(const std::string& title, const uint64_t version) {
    return ApplyGroupRenamedToRoster(roster, {.group_id = kGroupId, .title = title, .title_version = version},
                                     hikers_.alice.Id())
        .value();
  }
  /** What an app without the rule left here. */
  void Kept(const std::string& title, const uint64_t version) {
    GroupMetadata metadata = Metadata();
    metadata.title = title;
    metadata.title_version = version;
    ASSERT_TRUE(roster.UpsertMetadata(metadata));
  }
  void Recompute() { ASSERT_TRUE(grs::ApplyView(roster, kGroupId, Cards(), kNowMs)); }

  GroupMetadata Metadata() const { return roster.LoadMetadata(kGroupId).value().value(); }
  std::string Title() const { return Metadata().title; }
  uint64_t Version() const { return Metadata().title_version; }
  GroupChangeReason Reason(const GroupChange& change) const {
    const auto view = grs::CurrentView(roster, kGroupId, Cards(), kNowMs);
    const GroupChangeVerdict* verdict = view ? view->Verdict(grc::Id(change)) : nullptr;
    return verdict ? verdict->reason : GroupChangeReason::Folded;
  }
  bool HoldsFoldable() const { return grs::HoldsFoldable(roster, kGroupId, Cards(), kNowMs); }
  Roe<GroupChange> Renames(const Person& who, const std::string& title) {
    auto draft = grs::DraftRename(roster, kGroupId, who.Id(), who.Device().peer_id, title, Cards(), kNowMs);
    if (!draft) {
      return draft.error();
    }
    return who.Signed(std::move(*draft));
  }

  /** On the owner's device: its next statement, signed and kept. */
  GroupRosterStatement Folds() {
    std::vector<GroupRosterStatementMember> rows;
    const auto members = roster.ListMembers(kGroupId).value();
    for (const GroupRosterMember& m : members) {
      rows.push_back({m.member_identity, m.role, m.joined_at, m.added_by});
    }
    const Person& alice = hikers_.alice;
    GroupRosterStatement next = test::SignedStatement(
        hikers_.alice, grs::OwnerDraft(roster, Metadata(), rows, {}, {}, alice.Id(), alice.Key(), Cards(), kNowMs));
    Hears(next);
    return next;
  }

private:
  GroupCardLookup Cards() const { return hikers_.book.Lookup(); }

  Hikers& hikers_;
  InMemoryConversationStore threads_;

public:
  mutable InMemoryGroupRosterStore roster{threads_};
};

class GroupTitleTest : public ::testing::Test {
protected:
  Hikers hikers;
  Person& alice = hikers.alice;
  Person& bob = hikers.bob;
  Person& carol = hikers.carol;
  Person& dave = hikers.dave;
};

TEST_F(GroupTitleTest, TheNumbers) {
  EXPECT_TRUE(group_title::Counts(0, 7));
  EXPECT_TRUE(group_title::Counts(7 + kMaxVersionStep, 7));
  EXPECT_FALSE(group_title::Counts(8 + kMaxVersionStep, 7));
  EXPECT_TRUE(group_title::Counts(kLastVersion, kLastVersion - 1));
  EXPECT_TRUE(group_title::HasRoom(kLastWithRoom));
  EXPECT_FALSE(group_title::HasRoom(kLastWithRoom + 1));
  EXPECT_EQ(StartOver(0), StartOver(1));
  for (const uint64_t epoch : {uint64_t{1}, uint64_t{6}, uint64_t{1} << 30}) {
    EXPECT_GT(StartOver(epoch + 1), StartOver(epoch) + kMaxVersionStep) << "above what the epoch before could reach";
  }
  for (const uint64_t epoch : {uint64_t{1}, uint64_t{1} << 31, uint64_t{1} << 62, ~uint64_t{0}}) {
    EXPECT_TRUE(group_title::HasRoom(StartOver(epoch)));
    EXPECT_FALSE(group_title::Counts(kLastWithRoom + 1, StartOver(epoch))) << "what it replaces gives way to it";
  }
}

TEST_F(GroupTitleTest, ARenameOutOfReachDoesNotCountAndTheOwnerFoldsIt) {
  Device owner(hikers);
  Device member(hikers);
  const GroupChange far = bob.Rename("Far", 4 + kMaxVersionStep);
  const GroupChange last = carol.Rename("Last", 3 + kMaxVersionStep);
  for (Device* d : {&owner, &member}) {
    d->Hears(hikers.Statement(3));
    d->Hears(far);
    EXPECT_EQ(d->Title(), "Hikers");
    EXPECT_EQ(d->Reason(far), GroupChangeReason::TitleTooFar);
    d->Hears(last);
    EXPECT_EQ(d->Title(), "Last") << "the last version within reach";
  }
  EXPECT_TRUE(owner.HoldsFoldable());
  const GroupRosterStatement next = owner.Folds();
  EXPECT_TRUE(next.Folded(grc::Id(far)));
  EXPECT_EQ(next.title_version, 3 + kMaxVersionStep);
  member.Hears(next);
  member.Hears(far);
  for (Device* d : {&owner, &member}) {
    EXPECT_EQ(d->Title(), "Last") << "one folded without counting never counts";
    EXPECT_TRUE(d->roster.ListGroupChanges(kGroupId).value().empty());
  }
}

TEST_F(GroupTitleTest, AKeptTitleOutOfReachGivesWayToTheDefaultWhenTheStatementSaysNone) {
  Device device(hikers);
  device.Hears(hikers.Statement(0, ""));
  device.Kept("Set by hand", 0);
  device.Recompute();
  EXPECT_EQ(device.Title(), "Set by hand") << "one within reach stays";
  device.Kept("Far", kLastVersion);
  device.Recompute();
  EXPECT_EQ(device.Title(), kDefaultGroupTitle);
  EXPECT_EQ(device.Version(), 0u);
}

TEST_F(GroupTitleTest, TheOwnersMessageCountsWithinReachOnly) {
  Device device(hikers);
  EXPECT_TRUE(device.Hears("Early", 5 * kMaxVersionStep)) << "with no statement there is nothing to compare it with";
  device.Hears(hikers.Statement(3));
  EXPECT_EQ(device.Title(), "Hikers");
  EXPECT_FALSE(device.Hears("Far", 4 + kMaxVersionStep));
  EXPECT_EQ(device.Title(), "Hikers");
  EXPECT_TRUE(device.Hears("Near", 4));
  EXPECT_FALSE(device.Hears("Older", 4));
  EXPECT_EQ(device.Title(), "Near");
}

TEST_F(GroupTitleTest, AKeptTitleOutOfReachGivesWay) {
  Device device(hikers);
  device.Hears(hikers.Statement(3));
  device.Kept("Far", kLastVersion);
  EXPECT_TRUE(device.Hears("Near", 4)) << "the owner's next rename is not older than one that does not count";
  EXPECT_EQ(device.Title(), "Near");

  device.Kept("Far", kLastVersion);
  device.Recompute();
  EXPECT_EQ(device.Title(), "Hikers");
  EXPECT_EQ(device.Version(), 3u);

  device.Kept("Far", kLastVersion);
  const auto rename = device.Renames(carol, "Climbers");
  ASSERT_TRUE(rename);
  EXPECT_EQ(rename->title_version, 4u);

  device.Kept("Far", kLastVersion);
  EXPECT_EQ(device.Folds().title_version, 3u) << "nor does the owner's statement say it";
}

TEST_F(GroupTitleTest, AtTheEdgeOfReachARenameStillFindsAVersionOrIsRefused) {
  for (int n = 0; n < 8; ++n) {
    Device device(hikers);
    device.Hears(hikers.Statement(3));
    device.Hears(carol.Rename("Edge " + std::to_string(n), 3 + kMaxVersionStep));
    const auto by_member = device.Renames(dave, "Member's");
    if (by_member) {
      EXPECT_EQ(by_member->title_version, 3 + kMaxVersionStep);
      device.Hears(*by_member);
      EXPECT_EQ(device.Title(), "Member's");
    } else {
      EXPECT_EQ(by_member.error().message, kGroupRenameNotSetError);
    }
    const auto by_admin = device.Renames(bob, "Admin's");
    ASSERT_TRUE(by_admin) << "the higher role wins at one version";
    device.Folds();
    const auto after = device.Renames(dave, "After");
    ASSERT_TRUE(after) << "a statement moves the reach up";
    EXPECT_EQ(after->title_version, 4 + kMaxVersionStep);
  }
}

TEST_F(GroupTitleTest, AStatementWithNoRoomIsFollowedByOneThatStartsOver) {
  for (const uint64_t version : {kLastVersion, kLastWithRoom + 1}) {
    Device owner(hikers);
    owner.Hears(hikers.Statement(version, "Worn"));
    EXPECT_TRUE(owner.HoldsFoldable());
    const GroupRosterStatement next = owner.Folds();
    EXPECT_EQ(next.roster_epoch, 6u);
    EXPECT_EQ(next.title, "Worn") << "the title stays";
    EXPECT_EQ(next.title_version, StartOver(6));
    EXPECT_EQ(owner.Version(), StartOver(6));
    EXPECT_FALSE(owner.HoldsFoldable()) << "once";
    EXPECT_EQ(owner.Folds().roster_epoch, 6u) << "nothing new to say";
  }
  Device owner(hikers);
  owner.Hears(hikers.Statement(kLastWithRoom, "Fine"));
  EXPECT_FALSE(owner.HoldsFoldable());
  EXPECT_EQ(owner.Folds().title_version, kLastWithRoom);
}

TEST_F(GroupTitleTest, ARenameThatComesBeforeTheStatementItFollowsCountsWithIt) {
  Device owner(hikers);
  Device member(hikers);
  for (Device* d : {&owner, &member}) {
    d->Hears(hikers.Statement(kLastVersion, "Worn"));
  }
  const GroupRosterStatement over = owner.Folds();
  const auto rename = owner.Renames(carol, "Climbers");
  ASSERT_TRUE(rename);
  EXPECT_EQ(rename->title_version, StartOver(6) + 1);
  member.Hears(*rename);
  EXPECT_EQ(member.Title(), "Worn") << "older than what it holds, for now";
  member.Hears(over);
  EXPECT_EQ(member.Title(), "Climbers");

  Device behind(hikers); // it never heard the worn statement: the rename is out of reach until the new one comes
  behind.Hears(hikers.Statement(2, "Hikers", 4));
  behind.Hears(*rename);
  EXPECT_EQ(behind.Reason(*rename), GroupChangeReason::TitleTooFar);
  behind.Hears(over);
  EXPECT_EQ(behind.Title(), "Climbers");
}

// Two owners' apps without the rule let a version with no room in, and twice the version is started over. Everything
// said before each of them is sent again, in every order with the statements: nobody's title goes back.
TEST_F(GroupTitleTest, NothingSaidBeforeAStartOverComesBackNotAfterASecondOneEither) {
  Device owner(hikers);
  const GroupRosterStatement first = hikers.Statement(3);
  owner.Hears(first);
  std::vector<std::function<void(Device&)>> said;
  const auto renames = [&](const Person& who, const std::string& title) {
    const GroupChange change = owner.Renames(who, title).value();
    owner.Hears(change);
    said.push_back([change](Device& d) { d.Hears(change); });
  };
  const auto owner_renames = [&](const std::string& title) {
    const uint64_t version = owner.Version() + 1;
    EXPECT_TRUE(owner.Hears(title, version));
    said.push_back([title, version](Device& d) { d.Hears(title, version); });
  };
  const auto worn = [&](const std::string& title) {
    GroupRosterStatement bad = hikers.Statement(kLastVersion, title, owner.Metadata().roster_epoch + 1);
    owner.Hears(bad);
    said.push_back([bad](Device& d) { d.Hears(bad); });
    const GroupRosterStatement over = owner.Folds();
    said.push_back([over](Device& d) { d.Hears(over); });
    return over;
  };
  renames(carol, "Before 1");
  owner_renames("Before 2");
  const GroupRosterStatement once = worn("Worn 1");
  renames(dave, "Between 1");
  owner_renames("Between 2");
  const GroupRosterStatement twice = worn("Worn 2");
  EXPECT_GT(twice.title_version, once.title_version + 2) << "above the renames after the first";
  ASSERT_EQ(said.size(), 8u);

  std::vector<size_t> order(said.size());
  for (size_t i = 0; i < order.size(); ++i) {
    order[i] = i;
  }
  size_t orders = 0;
  do {
    Device device(hikers);
    device.Hears(first);
    for (const size_t i : order) {
      said[i](device);
    }
    ASSERT_EQ(device.Title(), "Worn 2") << "order " << orders;
    ASSERT_EQ(device.Version(), twice.title_version);
    ++orders;
  } while (orders < 100 && std::next_permutation(order.begin(), order.end()));
  std::mt19937 rng(11);
  for (int n = 0; n < 300; ++n) {
    std::shuffle(order.begin(), order.end(), rng);
    Device device(hikers);
    device.Hears(first);
    for (const size_t i : order) {
      said[i](device);
    }
    ASSERT_EQ(device.Title(), "Worn 2") << "shuffle " << n;
  }
}

TEST_F(GroupTitleTest, OfTwoRenamesAtOnceEveryDeviceShowsTheSame) {
  const GroupChange a = carol.Rename("Climbers", 2);
  const GroupChange b = dave.Rename("Walkers", 2);
  Device one(hikers);
  Device other(hikers);
  for (Device* d : {&one, &other}) {
    d->Hears(hikers.Statement(1));
    d->Hears(d == &one ? a : b);
    d->Hears(d == &one ? b : a);
  }
  EXPECT_EQ(one.Title(), other.Title());
  EXPECT_EQ(one.Folds().title, other.Title());
}

/** Members and the owner rename as they like, messages arrive late and in any order: all end with one title. */
TEST_F(GroupTitleTest, HonestRenamesEndTheSameEverywhere) {
  for (unsigned seed = 0; seed < 20; ++seed) {
    std::mt19937 rng(seed);
    std::vector<std::unique_ptr<Device>> devices;
    std::vector<std::vector<std::function<void(Device&)>>> mail(4);
    for (int d = 0; d < 4; ++d) {
      devices.push_back(std::make_unique<Device>(hikers));
      devices.back()->Hears(hikers.Statement(1));
    }
    const std::vector<Person*> who = {&alice, &bob, &carol, &dave};
    const auto send = [&](const size_t from, const std::function<void(Device&)>& message) {
      for (size_t d = 0; d < devices.size(); ++d) {
        if (d != from) {
          mail[d].push_back(message);
        }
      }
    };
    const auto deliver = [&](const size_t d) {
      if (!mail[d].empty()) {
        const size_t i = rng() % mail[d].size();
        mail[d][i](*devices[d]);
        mail[d].erase(mail[d].begin() + static_cast<std::ptrdiff_t>(i));
      }
    };
    for (int step = 0; step < 40; ++step) {
      const size_t d = rng() % devices.size();
      if (rng() % 3 != 0) {
        deliver(d);
      } else if (d == 0) {
        const GroupRosterStatement next = devices[0]->Folds();
        send(0, [next](Device& to) { to.Hears(next); });
      } else {
        const auto rename = devices[d]->Renames(*who[d], "Title " + std::to_string(step));
        ASSERT_TRUE(rename);
        devices[d]->Hears(*rename);
        send(d, [change = *rename](Device& to) { to.Hears(change); });
      }
    }
    for (size_t d = 0; d < devices.size(); ++d) {
      while (!mail[d].empty()) {
        deliver(d);
      }
    }
    const GroupRosterStatement last = devices[0]->Folds();
    for (const auto& device : devices) {
      device->Hears(last);
      EXPECT_EQ(device->Title(), last.title) << "seed " << seed;
      EXPECT_EQ(device->Version(), last.title_version) << "seed " << seed;
      EXPECT_EQ(grs::CopyState(device->roster, kGroupId), grs::CopyState(devices[0]->roster, kGroupId));
    }
  }
}

} // namespace
} // namespace pp::conversation
