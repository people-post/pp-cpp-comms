// A member's changes that never reach the owner, on the devices of a group: the real membership workflow and inbound step
// on each, and the messages carried by the test.
#include "conversation/hub/tests/GroupFlowKit.h"

namespace pp::conversation {
namespace {

using namespace flow_test;
using Kind = GroupMembershipControlType;
using Lost = GroupMembershipCodec::LostChange;

class GroupChangesLostFlowTest : public ::testing::Test {
protected:
  void SetUp() override {
    for (Party* p : {&alice, &bob, &carol}) {
      p->Knows(alice, {&alice, &bob, &carol});
    }
    ASSERT_TRUE(alice.groups.SignAndSendRoster(kGroup));
    Carry();
  }

  /** Every message to whom it is for, but none to `away`. */
  void Carry(const Party* away = nullptr) {
    while (!mail_.empty()) {
      const Sent sent = mail_.front();
      mail_.pop_front();
      for (Party* p : {&alice, &bob, &carol}) {
        if (p->id == sent.to && p != away) {
          const auto taken = p->Take(sent);
          EXPECT_TRUE(taken) << taken.error().message;
        }
      }
    }
  }

  /** Alice's next statement settles every change made before it. */
  void SettleAll() {
    GroupRosterStatement next = group_roster_sync::Held(alice.Metadata()).value();
    next.roster_epoch += 1;
    next.change_floor_epoch = next.roster_epoch;
    alice.Hears(alice.Signs(next));
    ASSERT_TRUE(alice.groups.SignAndSendRoster(kGroup));
  }

  static std::vector<Lost> Said(Party& party) {
    std::vector<Lost> said;
    const auto thread = party.threads.FindGroupThread(kGroup).value();
    const auto rows = party.threads.GetMessages(thread->id).value();
    for (const ThreadMessage& row : rows) {
      if (const auto line = GroupMembershipCodec::DecodeGroupChangesLostFromMessage(row)) {
        said.insert(said.end(), line->lost.begin(), line->lost.end());
      }
    }
    return said;
  }

  std::deque<Sent> mail_;
  std::shared_ptr<InMemoryStoreRelay> relay_ = InMemoryStoreRelay::Make();
  Party alice{"alice", mail_, relay_};
  Party bob{"bob", mail_, relay_};
  Party carol{"carol", mail_, relay_};
};

TEST_F(GroupChangesLostFlowTest, ARenameTheOwnerNeverHadIsToldToItsMakerAlone) {
  ASSERT_TRUE(bob.groups.RenameGroupShared(kGroup, "Walkers"));
  Carry(&alice);
  EXPECT_EQ(carol.Metadata().title, "Walkers");
  SettleAll();
  Carry();
  for (Party* p : {&alice, &bob, &carol}) {
    EXPECT_EQ(p->Metadata().title, "Hikers");
  }
  EXPECT_EQ(Said(bob), (std::vector<Lost>{{.kind = Lost::Kind::Rename, .title = "Walkers"}}));
  EXPECT_TRUE(Said(alice).empty());
  EXPECT_TRUE(Said(carol).empty());
  EXPECT_TRUE(mail_.empty()) << "the line goes nowhere";

  SettleAll();
  Carry();
  EXPECT_EQ(Said(bob).size(), 1u) << "once";
}

TEST_F(GroupChangesLostFlowTest, WhatTheOwnerFoldsIsNotTold) {
  ASSERT_TRUE(bob.groups.RenameGroupShared(kGroup, "Walkers"));
  Carry();
  ASSERT_TRUE(alice.groups.FoldNow(kGroup).value());
  Carry();
  for (Party* p : {&alice, &bob, &carol}) {
    EXPECT_EQ(p->Metadata().title, "Walkers");
    EXPECT_TRUE(Said(*p).empty());
  }
}

TEST_F(GroupChangesLostFlowTest, TheOwnersOwnThatItsStatementHasNoPlaceForIsTold) {
  for (const char* link : {"link-1", "link-2", "link-3"}) { // one more than an account may have
    alice.Makes({.kind = GroupChangeKind::LinkAdd,
                 .link_id = link,
                 .secret_hash = "hash",
                 .expires_at = util::NowUnixMs() + 86'400'000});
  }
  ASSERT_TRUE(alice.groups.SignRoster(kGroup));
  const std::vector<Lost> said = Said(alice);
  ASSERT_EQ(said.size(), 1u);
  EXPECT_EQ(said.front().kind, Lost::Kind::LinkAdd);
  EXPECT_TRUE(said.front().link_id.starts_with("link-"));
  ASSERT_TRUE(alice.groups.SignRoster(kGroup));
  EXPECT_EQ(Said(alice).size(), 1u);
}

TEST_F(GroupChangesLostFlowTest, TheLineFromTheWireIsRefused) {
  const auto line = GroupMembershipCodec::BuildSystemMessage(
      "direct", Kind::GroupChangesLost, "x",
      GroupMembershipCodec::EncodeGroupChangesLost({.group_id = kGroup, .lost = {{.kind = Lost::Kind::LinkAdd}}}),
      bob.id);
  ASSERT_TRUE(line);
  EXPECT_FALSE(carol.Take({.from = bob.id, .to = carol.id, .payload_json = line->payload_json}));
  EXPECT_TRUE(carol.Lines().empty());
}

} // namespace
} // namespace pp::conversation
