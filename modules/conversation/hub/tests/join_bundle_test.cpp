// What brings a newcomer into a group (the join bundle), by the size of the group: who the newcomer lists and whose cards
// it keeps while the owner is offline, each message within what one may carry, and a send that fails.
#include "conversation/GroupRosterSyncCodec.h"
#include "conversation/hub/tests/GroupFlowKit.h"
#include "delivery/types/MessagingLimits.h"

namespace pp::conversation {
namespace {

using namespace flow_test;
namespace codec = group_roster_sync_codec;

class JoinBundleTest : public ::testing::Test {
protected:
  void SetUp() override {
    for (Party* p : {&alice, &bob}) {
      p->Knows(alice, {&alice, &bob});
    }
  }

  /** The group with `others` more members, whose cards (each listing `devices` devices) the two devices keep. */
  void Grow(const size_t others, const int devices) {
    std::vector<std::string> names;
    for (int d = 1; d <= devices; ++d) {
      names.push_back(std::to_string(d));
    }
    for (size_t n = 0; n < others; ++n) {
      const test::Person person("person" + std::to_string(n));
      const AccountCard card = person.Card(names);
      for (Party* p : {&alice, &bob}) {
        p->Keep(card);
        ASSERT_TRUE(p->roster.UpsertMember(kGroup, {.member_identity = person.Id(), .role = MemberRole::Member}));
      }
      others_.push_back(person.Id());
    }
    ASSERT_TRUE(alice.groups.SignAndSendRoster(kGroup));
    Carry({&bob});
  }

  /** Hands `to` what is for them; what is for anyone else stays. */
  void Carry(const std::vector<Party*>& to) {
    std::deque<Sent> stays;
    while (!mail_.empty()) {
      const Sent sent = mail_.front();
      mail_.pop_front();
      const auto who = std::find_if(to.begin(), to.end(), [&sent](const Party* p) { return p->id == sent.to; });
      if (who == to.end()) {
        stays.push_back(sent);
        continue;
      }
      const auto taken = (*who)->Take(sent);
      EXPECT_TRUE(taken) << taken.error().message;
    }
    mail_ = std::move(stays);
  }

  /** Dave accepts `inviter`'s invite; the bundle waits in the mail. */
  void Accepts(Party& inviter) {
    ASSERT_TRUE(inviter.groups.InviteByIdentity(kGroup, dave.id));
    const auto invites = inviter.roster.ListOutboundPendingInvites(kGroup, util::NowUnixMs()).value();
    ASSERT_EQ(invites.size(), 1u);
    PendingGroupInvite invite = invites.front();
    invite.owner_identity = alice.id;
    dave.Invited(invite);
    Carry({&dave});
    const auto accepted = dave.groups.AcceptInvite(invite.invite_nonce);
    ASSERT_TRUE(accepted) << accepted.error().message;
    Carry({&inviter});
  }

  /** The details of the bundle's messages in the mail. */
  std::vector<std::string> Bundles() {
    std::vector<std::string> details;
    for (const Sent& sent : mail_) {
      const Object payload = ParseObject(sent.payload_json).value();
      if (sent.to == dave.id && payload.getString("control_type") == "member_joined") {
        details.push_back(payload.getString("detail").value());
      }
    }
    return details;
  }

  static std::vector<std::string> CardsIn(const std::string& detail) {
    std::vector<std::string> cards;
    ThreadMessage message;
    message.content_type = ChatContentType::System;
    Object payload;
    payload.set("control_type", "member_joined");
    payload.set("detail", detail);
    message.payload_json = DumpJson(payload);
    const auto joined = GroupMembershipCodec::DecodeMemberJoinedFromMessage(message).value();
    for (const auto& entry : joined.members) {
      if (entry.card) {
        cards.push_back(entry.member_identity);
      }
    }
    std::sort(cards.begin(), cards.end());
    return cards;
  }

  std::set<std::string> ListedBy(Party& p) {
    std::set<std::string> listed;
    const auto members = p.roster.ListMembers(kGroup).value();
    for (const GroupRosterMember& m : members) {
      listed.insert(m.member_identity);
    }
    return listed;
  }

  std::set<std::string> Everyone() {
    std::set<std::string> all(others_.begin(), others_.end());
    all.insert({alice.id, bob.id, dave.id});
    return all;
  }

  size_t CardsDaveKeeps() {
    return static_cast<size_t>(std::count_if(others_.begin(), others_.end(),
                                             [this](const std::string& other) { return dave.KeepsCardOf(other); }));
  }

  void ExpectDaveIsIn() {
    EXPECT_EQ(CardsDaveKeeps(), others_.size());
    ExpectDaveListsEveryone();
  }

  void ExpectDaveListsEveryone() {
    EXPECT_EQ(ListedBy(dave), Everyone());
    EXPECT_EQ(dave.Lines(), std::vector<GroupMembershipControlType>{GroupMembershipControlType::MemberJoined})
        << "one line, however many messages";
  }

  std::deque<Sent> mail_;
  std::shared_ptr<InMemoryStoreRelay> relay_ = InMemoryStoreRelay::Make();
  Party alice{"alice", mail_, relay_};
  Party bob{"bob", mail_, relay_};
  Party dave{"dave", mail_, relay_};
  std::vector<std::string> others_;
};

struct Size {
  size_t members = 0;
  int devices = 1;
};
class JoinBundleSizeTest : public JoinBundleTest, public ::testing::WithParamInterface<Size> {};

TEST_P(JoinBundleSizeTest, TheNewcomerListsEveryoneAndHasTheirCardsWithTheOwnerOffline) {
  Grow(GetParam().members - 2, GetParam().devices);
  Accepts(bob);
  const std::vector<std::string> bundles = Bundles();
  size_t bytes = 0;
  for (const std::string& detail : bundles) {
    bytes += detail.size();
  }
  EXPECT_LE(bundles.size(), 8u);
  RecordProperty("messages", static_cast<int>(bundles.size()));
  RecordProperty("kilobytes", static_cast<int>(bytes / 1024));
  Carry({&dave});
  ExpectDaveListsEveryone();
  RecordProperty("cards", static_cast<int>(CardsDaveKeeps()));
  EXPECT_GE(CardsDaveKeeps(), std::min<size_t>(others_.size(), 8)) << "at the least one with each message";
}

INSTANTIATE_TEST_SUITE_P(Groups, JoinBundleSizeTest,
                         ::testing::Values(Size{4, 1}, Size{8, 1}, Size{8, 3}, Size{8, 5}, Size{10, 1}, Size{10, 3},
                                           Size{10, 5}, Size{17, 1}, Size{17, 3}, Size{17, 5},
                                           Size{kMaxGroupMembers - 1, 1}, Size{kMaxGroupMembers - 1, 3},
                                           Size{kMaxGroupMembers - 1, 5}),
                         [](const auto& info) {
                           return std::to_string(info.param.members) + "Members" + std::to_string(info.param.devices) +
                                  "Devices";
                         });

TEST_F(JoinBundleTest, TheOwnersInviteBringsThemInTheSameWay) {
  Grow(15, 3);
  Accepts(alice);
  EXPECT_GT(Bundles().size(), 1u);
  Carry({&dave});
  ExpectDaveIsIn();
}

TEST_F(JoinBundleTest, TheFirstMessageHasTheOwnersCardAndTheOthersFollowByAccount) {
  bob.Keep(alice.Card());
  Grow(12, 2);
  Accepts(bob);
  const std::vector<std::string> bundles = Bundles();
  ASSERT_GT(bundles.size(), 1u);
  std::vector<std::string> expected = others_;
  std::sort(expected.begin(), expected.end());
  size_t from = 0;
  for (size_t n = 0; n < bundles.size(); ++n) {
    std::vector<std::string> cards = CardsIn(bundles[n]);
    EXPECT_EQ(std::erase(cards, alice.id), n == 0 ? 1u : 0u) << n;
    ASSERT_LE(from + cards.size(), expected.size());
    EXPECT_TRUE(std::equal(cards.begin(), cards.end(), expected.begin() + static_cast<std::ptrdiff_t>(from))) << n;
    from += cards.size();
  }
  EXPECT_EQ(from, expected.size());
}

TEST_F(JoinBundleTest, EachMessageProvesTheJoinByItselfInAnyOrderAndTwice) {
  Grow(15, 3);
  Accepts(bob);
  std::deque<Sent> all;
  std::copy_if(mail_.begin(), mail_.end(), std::back_inserter(all), [this](const Sent& s) { return s.to == dave.id; });
  ASSERT_GT(all.size(), 2u);
  EXPECT_TRUE(dave.Take(all.back())) << "the last alone";
  EXPECT_EQ(ListedBy(dave), Everyone());
  std::reverse(all.begin(), all.end());
  for (int twice = 0; twice < 2; ++twice) {
    for (const Sent& sent : all) {
      EXPECT_TRUE(dave.Take(sent));
    }
  }
  ExpectDaveIsIn();
}

TEST_F(JoinBundleTest, ALateMessageAfterTheOwnersFoldStillBringsItsCards) {
  Grow(15, 3);
  Accepts(bob);
  std::deque<Sent> late;
  for (auto at = mail_.begin(); at != mail_.end();) {
    if (at->to == dave.id && !late.empty()) {
      late.push_back(*at);
      at = mail_.erase(at);
    } else {
      if (at->to == dave.id) {
        late.push_back({}); // the first goes in time
      }
      ++at;
    }
  }
  late.pop_front();
  ASSERT_FALSE(late.empty());
  Carry({&dave, &alice});
  ASSERT_TRUE(alice.groups.FoldNow(kGroup).value());
  Carry({&dave});
  for (const Sent& sent : late) {
    EXPECT_TRUE(dave.Take(sent));
  }
  ExpectDaveIsIn();
}

TEST_F(JoinBundleTest, ASendThatFailsIsSaidAndGoesAgain) {
  std::vector<std::pair<int64_t, std::function<void()>>> later;
  bob.groups.SetFoldLater(
      [&later](const int64_t delay_ms, std::function<void()> job) { later.emplace_back(delay_ms, std::move(job)); });
  Grow(15, 3);
  int tries = 0;
  bob.post.refuses = [this, &tries](const std::string& to) { return to == dave.id && tries++ > 0; }; // the invite goes
  Accepts(bob);
  EXPECT_TRUE(Bundles().empty());
  EXPECT_TRUE(bob.groups.IsMemberUnreachable(kGroup, dave.id));
  ASSERT_EQ(later.size(), 1u);
  EXPECT_GT(later.front().first, 0);

  later.front().second(); // still refused
  EXPECT_TRUE(bob.groups.IsMemberUnreachable(kGroup, dave.id));
  ASSERT_EQ(later.size(), 2u);
  EXPECT_GT(later[1].first, later[0].first);

  bob.post.refuses = nullptr;
  later[1].second();
  EXPECT_FALSE(bob.groups.IsMemberUnreachable(kGroup, dave.id));
  EXPECT_EQ(later.size(), 2u);
  Carry({&dave});
  ExpectDaveIsIn();
}

// The statement leaves no room for the add that brings them in: a bundle without it proves nothing, so none goes, and the
// one who invited is told.
TEST_F(JoinBundleTest, AnAddWithNoRoomBesideTheStatementIsSaid) {
  std::vector<std::function<void()>> later;
  bob.groups.SetFoldLater([&later](int64_t, std::function<void()> job) { later.push_back(std::move(job)); });
  Grow(3, 1);
  const GroupRosterStatement large = alice.Removed(320);
  for (Party* p : {&alice, &bob}) {
    p->Hears(large);
  }
  Accepts(bob);
  EXPECT_TRUE(ListedBy(bob).contains(dave.id)) << "the add stands";
  EXPECT_TRUE(Bundles().empty());
  EXPECT_TRUE(bob.groups.IsMemberUnreachable(kGroup, dave.id));
  EXPECT_EQ(bob.groups.ListUnreachable(kGroup), std::vector<std::string>{dave.id});
  EXPECT_EQ(later.size(), 1u) << "tried again: the owner's next statement may list them";
}

// A group message that did not reach them is another matter: the bundle on its way does not clear that.
TEST_F(JoinBundleTest, ABundleQueuedClearsOnlyItsOwnMark) {
  std::vector<std::function<void()>> later;
  bob.groups.SetFoldLater([&later](int64_t, std::function<void()> job) { later.push_back(std::move(job)); });
  Grow(3, 1);
  int tries = 0;
  bob.post.refuses = [this, &tries](const std::string& to) { return to == dave.id && tries++ > 0; };
  Accepts(bob);
  ASSERT_TRUE(bob.groups.IsMemberUnreachable(kGroup, dave.id));
  bob.groups.MarkMemberUnreachable(kGroup, dave.id); // a group message's failed delivery says so too
  bob.post.refuses = nullptr;
  ASSERT_EQ(later.size(), 1u);
  later.front()();
  EXPECT_FALSE(Bundles().empty());
  EXPECT_TRUE(bob.groups.IsMemberUnreachable(kGroup, dave.id));
  bob.groups.ClearMemberUnreachable(kGroup, dave.id); // one that is delivered
  EXPECT_FALSE(bob.groups.IsMemberUnreachable(kGroup, dave.id));
}

TEST_F(JoinBundleTest, WhoWasRemovedMeanwhileIsNotBroughtInAgain) {
  std::vector<std::function<void()>> later;
  alice.groups.SetFoldLater([&later](int64_t, std::function<void()> job) { later.push_back(std::move(job)); });
  Grow(3, 1);
  int tries = 0;
  alice.post.refuses = [this, &tries](const std::string& to) { return to == dave.id && tries++ > 0; };
  Accepts(alice);
  alice.post.refuses = nullptr;
  ASSERT_TRUE(alice.groups.RemoveMemberByIdentity(kGroup, dave.id));
  mail_.clear();
  for (size_t n = 0; n < later.size(); ++n) {
    later[n]();
  }
  EXPECT_TRUE(Bundles().empty());
}

} // namespace
} // namespace pp::conversation
