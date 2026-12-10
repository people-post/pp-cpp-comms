// The group's relay (live-sessions LS009 change 5, S5e step 4): a member follows the newest numbered notice from the
// group's owner and nothing else; an owner that numbers its moves no longer moves the group by its `call_sfu_attach`.
#include "calls/CallGroupRelay.h"

#include <gtest/gtest.h>

#include <string>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

constexpr const char* kOwner = "account:alice";

CallGroupRelayDetail Notice(const uint64_t version, const std::string& relay, const std::string& owner = kOwner) {
  CallGroupRelayDetail notice;
  notice.call_id = "call:g";
  notice.version = version;
  notice.relay = relay;
  notice.relay_multiaddr = "/ip4/203.0.113.7/udp/4001/quic-v1/p2p/" + relay;
  notice.owner = owner;
  return notice;
}

TEST(CallGroupRelayTest, AMemberFollowsTheOwnersNewerNoticesOnly) {
  CallGroupRelay known;
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(1, "relay1"), kOwner, kOwner, ""), GroupRelayStep::Move)
      << "the first word: take it";
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(1, "relay1"), kOwner, kOwner, "relay1"), GroupRelayStep::Record)
      << "already there: noted, no move";

  known = GroupRelayOf(Notice(2, "relay2"));
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(3, "relay3"), kOwner, kOwner, "relay2"), GroupRelayStep::Move);
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(2, "relay2"), kOwner, kOwner, "relay2"), GroupRelayStep::Ignore)
      << "a repeat";
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(1, "relay1"), kOwner, kOwner, "relay2"), GroupRelayStep::Ignore)
      << "an older move arriving late does not send the member back";
}

TEST(CallGroupRelayTest, OnlyTheOwnerByTheRuleIsFollowed) {
  const CallGroupRelay known;
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(5, "relayX", "account:bob"), "account:bob", kOwner, ""),
            GroupRelayStep::Ignore)
      << "a member that is not the owner";
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(5, "relayX", "account:bob"), kOwner, kOwner, ""),
            GroupRelayStep::Ignore)
      << "the notice names another announcer than its sender";
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(5, "relayX"), kOwner, "", ""), GroupRelayStep::Ignore)
      << "no owner known (no rows yet)";
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(0, "relayX"), kOwner, kOwner, ""), GroupRelayStep::Ignore)
      << "no version";
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(1, ""), kOwner, kOwner, ""), GroupRelayStep::Ignore) << "no relay";
}

TEST(CallGroupRelayTest, ANewOwnerIsFollowedFromItsOwnNumbersAndTheFormerOwnerIsNot) {
  // Alice owned the group at version 7; she left and Bob (the next by the rule) hands over. He may not have seen her
  // last number: his notice is his, followed at whatever number it starts. Her late notice is no longer the owner's.
  const CallGroupRelay known = GroupRelayOf(Notice(7, "relay1"));
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(6, "relay1", "account:bob"), "account:bob", "account:bob", "relay1"),
            GroupRelayStep::Record);
  EXPECT_EQ(DecideGroupRelayNotice(known, Notice(8, "relay2"), kOwner, "account:bob", "relay1"),
            GroupRelayStep::Ignore);
}

TEST(CallGroupRelayTest, AnOwnersAttachIsAMoveOnlyWhileItDoesNotNumberItsMoves) {
  CallGroupRelay known;
  EXPECT_TRUE(OwnerAttachIsAMove(known, kOwner)) << "a released owner: its call_sfu_attach moves the group";
  known = GroupRelayOf(Notice(1, "relay1"));
  EXPECT_FALSE(OwnerAttachIsAMove(known, kOwner)) << "it numbers its moves: its attach is its stream";
  EXPECT_TRUE(OwnerAttachIsAMove(known, "account:bob")) << "a new owner that has not numbered any";
}

TEST(CallGroupRelayTest, TheOwnersNextNoticeIsOneMoreThanAnyKnown) {
  CallGroupRelay known;
  CallGroupRelayDetail next = NextGroupRelay(known, "call:g", "relay1", "/ip4/1.2.3.4/udp/1/quic-v1", kOwner);
  EXPECT_EQ(next.version, 1u);
  EXPECT_EQ(next.relay, "relay1");
  EXPECT_EQ(next.owner, kOwner);
  known = GroupRelayOf(Notice(7, "relay1"));
  next = NextGroupRelay(known, "call:g", "relay1", "", "account:bob");
  EXPECT_EQ(next.version, 8u) << "a hand-over goes on from the number it knows";
  EXPECT_EQ(next.owner, "account:bob");
}

} // namespace
} // namespace pp::calls
