// The owner's device, when its statement has no room to name every change it takes in: it signs the ones after by itself.
#include "conversation/GroupChangePlaces.h"
#include "conversation/hub/tests/GroupFlowKit.h"

#include <gtest/gtest.h>

#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

using flow_test::kGroup;
using flow_test::Party;
using flow_test::Sent;
using test::Person;
namespace grs = group_roster_sync;

class FoldInPartsTest : public ::testing::Test {
protected:
  void SetUp() override {
    alice.Knows(alice, {&alice});
    alice.Keep(before.Card());
    alice.Keep(between.Card());
    alice.groups.SetFoldLater([this](int64_t, std::function<void()> job) { later_.push_back(std::move(job)); });
  }

  /**
   * A full group with every link it may have, which apps without the most of G027 handed on nine times, last to Alice,
   * whose device holds as many titles by a member as there are places for, each made, it says, on a statement far ahead:
   * no floor settles one. Without all its links the statement is still about at its most.
   */
  void AliceHolds(const pp::ExtArea& area) {
    GroupRosterStatement s{.group_id = kGroup, .roster_epoch = 20, .title = "Hikers", .title_version = 1, .ext = area};
    s.members = {
        {.identity = alice.id, .role = MemberRole::Owner}, {.identity = before.Id()}, {.identity = between.Id()}};
    while (s.members.size() < kMaxGroupMembers) {
      s.members.push_back({.identity = "account:" + std::string(39, 'm') + std::to_string(1000 + s.members.size()),
                           .joined_at = 1,
                           .added_by = before.Id()});
    }
    for (const GroupRosterStatementMember& m : s.members) {
      for (size_t n = 0; n < kMaxLiveLinks; ++n) {
        s.links.push_back({.link_id = std::string(60, 'b') + std::to_string(1000 + s.links.size()),
                           .secret_hash = std::string(64, 'c'),
                           .maker = m.identity,
                           .expires_at = util::NowUnixMs() + 1'000'000'000,
                           .max_uses = 50});
      }
    }
    std::vector<std::unique_ptr<Person>> owners;
    for (size_t n = 0; n < 9; ++n) {
      owners.push_back(std::make_unique<Person>("owner" + std::to_string(n)));
    }
    for (size_t n = 0; n < owners.size(); ++n) {
      const std::string to = n + 1 < owners.size() ? owners[n + 1]->Id() : alice.id;
      s.owner_chain.push_back(
          group_roster_statement::SignTransfer(*owners[n], owners[n]->Key(), kGroup, to, n + 1).value());
    }
    alice.Hears(alice.Signs(std::move(s)));
    std::vector<GroupChange> titles;
    for (size_t n = 0; n < kPlacesFromLater; ++n) {
      GroupChange title = before.Rename("T" + std::to_string(n), 2 + n);
      title.group_id = kGroup;
      title.base_epoch = 1000;
      titles.push_back(before.Signed(std::move(title)));
    }
    const GroupCardLookup cards = [this](const std::string& account) { return alice.CardOf(account); };
    ASSERT_TRUE(grs::HoldCarried(alice.roster, titles, cards, util::NowUnixMs()));
    ASSERT_TRUE(grs::ApplyView(alice.roster, kGroup, cards, util::NowUnixMs()));
    ASSERT_EQ(Held(), kPlacesFromLater);
  }
  size_t Held() { return alice.roster.ListGroupChanges(kGroup).value().size(); }
  /** Runs what her device scheduled, and what that did; how many there were. */
  size_t RunsLater() {
    size_t ran = 0;
    for (; !later_.empty() && ran < 10; ++ran) {
      const auto job = std::move(later_.front());
      later_.pop_front();
      job();
    }
    return ran;
  }

  std::deque<Sent> mail_;
  std::deque<std::function<void()>> later_;
  std::shared_ptr<content::testing::InMemoryStoreRelay> relay_ = content::testing::InMemoryStoreRelay::Make();
  Party alice{"alice", mail_, relay_};
  Person before{"before"};
  Person between{"between"};
};

TEST_F(FoldInPartsTest, TheStatementForTheRestFollowsWithoutBeingAskedFor) {
  AliceHolds({});
  ASSERT_TRUE(alice.groups.FoldNow(kGroup).value());
  EXPECT_GT(Held(), 0u) << "no room to name them all";
  EXPECT_LT(Held(), kPlacesFromLater);
  const size_t followed = RunsLater();
  EXPECT_GE(followed, 1u);
  EXPECT_LT(followed, 10u) << "and no more than it takes";
  EXPECT_EQ(Held(), 0u);
}

// Over the most with nothing left to give, as an older app may have left it: no statement after another for ever.
TEST_F(FoldInPartsTest, OneWithNoRoomForAnyNameIsNotFollowedByAnother) {
  AliceHolds(pp::ExtArea::FromEntries({{.type = 0x0042, .value = std::vector<uint8_t>(4000, 1)}}).value());
  ASSERT_TRUE(alice.groups.FoldNow(kGroup).value());
  EXPECT_EQ(Held(), kPlacesFromLater);
  EXPECT_EQ(RunsLater(), 0u);
  const uint64_t epoch = alice.Metadata().roster_epoch;
  ASSERT_TRUE(alice.groups.FoldNow(kGroup));
  EXPECT_EQ(alice.Metadata().roster_epoch, epoch) << "nor does it say the same again as a new one";
}

} // namespace
} // namespace pp::conversation
