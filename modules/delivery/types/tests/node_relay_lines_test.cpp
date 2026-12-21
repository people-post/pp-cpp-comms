// A node relay's rows read as data (ReadNodeRelayLine): the app words them; a row that is none of them reads none.

#include "delivery/types/NodeRelayLines.h"

#include <gtest/gtest.h>

#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

RelayId IdOf(const uint8_t fill) {
  return RelayId::FromRaw(ByteVector(kRelayIdBytes, fill)).value();
}

ThreadMessage Row(const std::string& control_type, const std::string& detail, const std::string& extra = "") {
  ThreadMessage row;
  row.content_type = ChatContentType::System;
  std::string escaped;
  for (const char c : detail) {
    if (c == '"') {
      escaped += '\\';
    }
    escaped += c;
  }
  row.payload_json = R"({"control_type":")" + control_type + R"(","detail":")" + escaped + "\"" + extra + "}";
  return row;
}

TEST(NodeRelayLinesTest, AnInvitesRowReadsItsAccountsDatesAndThisDevicesMark) {
  const std::string relay = IdOf(0x21).ToString();
  const std::string detail =
      R"({"relay_id":")" + relay +
      R"(","invitee":"account:bob","owner":{"state":"issued","version":1},"invite":{"provider":"account:ann","expires_at":1800000000000},"link":"x"})";
  auto read = ReadNodeRelayLine(Row(node_relay_line::kInviteControlType, detail, R"(,"to_us":true,"line":"not_now")"));
  ASSERT_TRUE(read);
  EXPECT_EQ(read->kind, NodeRelayLineKind::Invite);
  EXPECT_EQ(read->relay_id, IdOf(0x21));
  EXPECT_EQ(read->owner, "account:ann");
  EXPECT_EQ(read->invitee, "account:bob");
  EXPECT_TRUE(read->to_us);
  EXPECT_EQ(read->invite_state, NodeInviteLineState::NotNow);
  EXPECT_EQ(read->invite_expires_at, 1800000000000);

  read = ReadNodeRelayLine(Row(node_relay_line::kInviteControlType, detail));
  ASSERT_TRUE(read);
  EXPECT_FALSE(read->to_us) << "the owner's";
  EXPECT_EQ(read->invite_state, NodeInviteLineState::Waiting);

  const std::string later =
      R"({"relay_id":")" + relay + R"(","invitee":"account:bob","owner":{"state":"revoked","version":2}})";
  EXPECT_FALSE(ReadNodeRelayLine(Row(node_relay_line::kInviteControlType, later))) << "v0.46.0's later state: none";
}

TEST(NodeRelayLinesTest, APayLinesRowReadsItsStateAmountAndDates) {
  const std::string relay = IdOf(0x21).ToString();
  auto card = ReadNodeRelayLine(Row(
      node_relay_line::kPayCardControlType,
      R"({"relay_id":")" + relay +
          R"(","owner":"account:ann","reference":"ref-1","state":"seen","network":"devnet","amount":"300","received":"100","seen":"200","payable":true})"));
  ASSERT_TRUE(card);
  EXPECT_EQ(card->kind, NodeRelayLineKind::PayCard);
  EXPECT_EQ(card->owner, "account:ann");
  EXPECT_EQ(card->card_state, NodePayCardState::Seen);
  EXPECT_EQ(card->amount, "300");
  EXPECT_EQ(card->received, "100");
  EXPECT_EQ(card->seen, "200");
  EXPECT_EQ(card->network, "devnet");
  EXPECT_TRUE(card->payable);
  EXPECT_FALSE(ReadNodeRelayLine(Row(node_relay_line::kPayCardControlType,
                                     R"({"relay_id":")" + relay + R"(","owner":"account:ann","state":"lost"})")))
      << "not a card state";

  const std::string dated = R"({"relay_id":")" + relay + R"(","owner":"account:ann","until":1800000000000})";
  EXPECT_EQ(ReadNodeRelayLine(Row(node_relay_line::kPaySeenControlType, dated))->until, 1800000000000);
  EXPECT_EQ(ReadNodeRelayLine(Row(node_relay_line::kPayEndingControlType, dated))->until, 1800000000000);
  const auto stops = ReadNodeRelayLine(Row(node_relay_line::kNodeStopsControlType, dated));
  ASSERT_TRUE(stops);
  EXPECT_EQ(stops->kind, NodeRelayLineKind::NodeStops);
  EXPECT_EQ(stops->ends_at, 1800000000000);

  EXPECT_FALSE(ReadNodeRelayLine(Row("file_offer", dated))) << "another kind";
  ThreadMessage text;
  text.content_type = ChatContentType::Text;
  EXPECT_FALSE(ReadNodeRelayLine(text));
}

TEST(NodeRelayLinesTest, StoredNamesRoundTrip) {
  for (const auto state : {NodeInviteLineState::Joined, NodeInviteLineState::NotNow, NodeInviteLineState::Ended}) {
    EXPECT_EQ(NodeInviteLineStateFrom(NodeInviteLineStateName(state)), state);
  }
  EXPECT_EQ(NodeInviteLineStateName(NodeInviteLineState::Waiting), "");
  EXPECT_EQ(NodeInviteLineStateFrom("unknown"), NodeInviteLineState::Waiting);
  for (const auto state :
       {NodePayCardState::Pending, NodePayCardState::Seen, NodePayCardState::Credited, NodePayCardState::Expired}) {
    EXPECT_EQ(NodePayCardStateFrom(NodePayCardStateName(state)), state);
  }
}

} // namespace
} // namespace pp::delivery
