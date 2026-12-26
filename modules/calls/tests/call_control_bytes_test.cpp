// What a call's control messages say, byte for byte, as v0.83.1 writes them: every type with all its fields and with the
// fewest, written and read, and what is refused. Apps in use read and write these bytes, so a row never changes: a new
// field is a new row beside it.
#include "calls/CallControlCodec.h"

#include "common/ValueJson.h"

#include <gtest/gtest.h>

#include <functional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using Type = CallControlType;
using Codec = CallControlCodec;

/** The detail of `bytes` read and written again; empty when it is refused. */
using Again = std::function<std::string(const std::string& bytes)>;

template <typename Detail>
Again ReadAndWrite(Roe<Detail> (*read)(const std::string&), Roe<std::string> (*write)(const Detail&)) {
  return [read, write](const std::string& bytes) {
    const auto detail = read(bytes);
    return detail ? write(*detail).value() : std::string();
  };
}

struct Row {
  Type type;
  std::string written;
  /** v0.83.1's. */
  std::string bytes;
  Again again;
};

template <typename Detail>
Row RowOf(const Type type, const Detail& detail, Roe<std::string> (*write)(const Detail&),
          Roe<Detail> (*read)(const std::string&), std::string bytes) {
  return {type, write(detail).value(), std::move(bytes), ReadAndWrite<Detail>(read, write)};
}

CallRosterEntry FullEntry() {
  return {.identity = "account:guest",
          .state = CallParticipantState::Joined,
          .audio_muted = true,
          .video_enabled = true,
          .on_hold = true,
          .video_paused = true,
          .brought_by = "account:ann",
          .joined_at = 1700000000123};
}

const CallPeerCaps kCaps{.media_relay = true, .mobility = MobilityClass::Mobile, .present = true};

std::vector<Row> Rows() {
  const CallInviteDetail invite{
      .call_id = "call:1",
      .inviter_identity = "account:ann",
      .invitee_identity = "account:bob",
      .media_mode = CallMediaMode::Video,
      .video_allowed = true,
      .origin_group_id = "group:g1",
      .guest = true,
      .brought_by = "account:ann",
      .group_copy = GroupCopyState{.statement_epoch = 7, .changes_hash = "abcd"},
      .sfu_hint = "12D3KooWHint",
      .planned_hop = CallPlannedHop{"12D3KooWHop", "/ip4/192.0.2.1/tcp/4001/p2p/12D3KooWHop"},
      .expires_at = 1700000060000,
      .participants = {FullEntry(), {.identity = "account:bob", .state = CallParticipantState::Ringing}},
      .media_epoch = 3,
      .media_key_id = "key-3",
      .media_key_b64 = "a2V5",
      .listen_multiaddrs = {"/ip4/192.0.2.2/tcp/4001/p2p/12D3KooWAnn"},
      .libp2p_peer_id = "12D3KooWAnn",
      .caps = kCaps,
      .circuit_parked = {"12D3KooWR1", "12D3KooWR2"},
      .removals = {{"account:eve", 1}},
      .offer_amount_minor = 250,
      .floor_minor = 200,
      .currency = "pp_credit"};
  const CallInviteDetail invite_least{
      .call_id = "call:1", .inviter_identity = "account:ann", .invitee_identity = "account:bob"};
  const CallAcceptDetail accept{.call_id = "call:1",
                                .identity = "account:bob",
                                .audio_muted = true,
                                .video_enabled = true,
                                .listen_multiaddrs = {"/ip4/192.0.2.3/tcp/4001/p2p/12D3KooWBob"},
                                .libp2p_peer_id = "12D3KooWBob",
                                .caps = kCaps,
                                .charge_decision = CallCharge::TakeAll,
                                .offer_amount_minor = 250,
                                .video_allowed = false,
                                .hop_report = {.planned_hop_ok = true, .reachable_hops = {"12D3KooWHop"}},
                                .circuit_parked = {"12D3KooWR1"}};
  return {
      RowOf(
          Type::CallInvite, invite, &Codec::EncodeInvite, &Codec::DecodeInvite,
          R"({"call_id":"call:1","inviter_identity":"account:ann","invitee_identity":"account:bob","media_mode":"video","origin_group_id":"group:g1","guest":true,"brought_by":"account:ann","group_copy":{"statement_epoch":7,"changes_hash":"abcd"},"sfu_hint":"12D3KooWHint","planned_hop":"12D3KooWHop","planned_hop_ma":"/ip4/192.0.2.1/tcp/4001/p2p/12D3KooWHop","expires_at":1700000060000,"participants":[{"identity":"account:guest","state":"joined","audio_muted":true,"video_enabled":true,"on_hold":true,"video_paused":true,"guest":true,"brought_by":"account:ann","joined_at":1700000000123},{"identity":"account:bob","state":"ringing","audio_muted":false,"video_enabled":false}],"media_epoch":3,"media_key_id":"key-3","media_key_b64":"a2V5","listen_multiaddrs":["/ip4/192.0.2.2/tcp/4001/p2p/12D3KooWAnn"],"libp2p_peer_id":"12D3KooWAnn","caps":{"v":1,"media_relay":true,"mobility":"mobile"},"offer_amount_minor":250,"floor_minor":200,"currency":"pp_credit","video_allowed":true,"circuit_parked":["12D3KooWR1","12D3KooWR2"],"removals":[{"identity":"account:eve","n":1}]})"),
      RowOf(
          Type::CallInvite, invite_least, &Codec::EncodeInvite, &Codec::DecodeInvite,
          R"({"call_id":"call:1","inviter_identity":"account:ann","invitee_identity":"account:bob","media_mode":"voice","video_allowed":false})"),
      RowOf(
          Type::CallAccept, accept, &Codec::EncodeAccept, &Codec::DecodeAccept,
          R"({"call_id":"call:1","identity":"account:bob","audio_muted":true,"video_enabled":true,"listen_multiaddrs":["/ip4/192.0.2.3/tcp/4001/p2p/12D3KooWBob"],"libp2p_peer_id":"12D3KooWBob","caps":{"v":1,"media_relay":true,"mobility":"mobile"},"charge_decision":"take_all","offer_amount_minor":250,"video_allowed":false,"planned_hop_ok":true,"reachable_hops":["12D3KooWHop"],"circuit_parked":["12D3KooWR1"]})"),
      RowOf(Type::CallAccept, CallAcceptDetail{.call_id = "call:1", .identity = "account:bob"}, &Codec::EncodeAccept,
            &Codec::DecodeAccept,
            R"({"call_id":"call:1","identity":"account:bob","audio_muted":false,"video_enabled":false})"),
      RowOf(
          Type::CallAccept, CallAcceptDetail{.call_id = "call:1", .identity = "account:bob", .offer_amount_minor = 250},
          &Codec::EncodeAccept, &Codec::DecodeAccept,
          R"({"call_id":"call:1","identity":"account:bob","audio_muted":false,"video_enabled":false,"charge_decision":"waive","offer_amount_minor":250})"),
      RowOf(Type::CallDecline, CallDeclineDetail{"call:1", "account:bob"}, &Codec::EncodeDecline, &Codec::DecodeDecline,
            R"({"call_id":"call:1","identity":"account:bob"})"),
      RowOf(Type::CallLeave, CallLeaveDetail{"call:1", "account:bob"}, &Codec::EncodeLeave, &Codec::DecodeLeave,
            R"({"call_id":"call:1","identity":"account:bob"})"),
      RowOf(
          Type::CallRoster,
          CallRosterDetail{.call_id = "call:1",
                           .media_epoch = 4,
                           .participants = {FullEntry(), {.identity = "account:bob"}},
                           .removals = {{"account:eve", 1}, {"account:dan", 2}}},
          &Codec::EncodeRoster, &Codec::DecodeRoster,
          R"({"call_id":"call:1","media_epoch":4,"participants":[{"identity":"account:guest","state":"joined","audio_muted":true,"video_enabled":true,"on_hold":true,"video_paused":true,"guest":true,"brought_by":"account:ann","joined_at":1700000000123},{"identity":"account:bob","state":"joined","audio_muted":false,"video_enabled":false}],"removals":[{"identity":"account:eve","n":1},{"identity":"account:dan","n":2}]})"),
      RowOf(
          Type::CallMediaKey,
          CallMediaKeyDetail{.call_id = "call:1",
                             .media_epoch = 5,
                             .media_key_id = "key-5",
                             .media_key_b64 = "a2V5",
                             .removals = {{"account:eve", 3}}},
          &Codec::EncodeMediaKey, &Codec::DecodeMediaKey,
          R"({"call_id":"call:1","media_epoch":5,"media_key_id":"key-5","media_key_b64":"a2V5","removals":[{"identity":"account:eve","n":3}]})"),
      RowOf(Type::CallEnded, CallEndedDetail{"call:1", 61000}, &Codec::EncodeEnded, &Codec::DecodeEnded,
            R"({"call_id":"call:1","duration_ms":61000})"),
      RowOf(
          Type::CallSummary,
          CallSummaryDetail{.call_id = "call:1",
                            .media_mode = CallMediaMode::Video,
                            .outcome = CallOutcome::Completed,
                            .duration_ms = 61000,
                            .talk_started_at = 1700000000123,
                            .group = true,
                            .started = true},
          &Codec::EncodeSummary, &Codec::DecodeSummary,
          R"({"call_id":"call:1","media_mode":"video","outcome":"completed","duration_ms":61000,"talk_started_at":1700000000123,"group":true,"started":true})"),
      RowOf(Type::CallSummary, CallSummaryDetail{.call_id = "call:1", .outcome = CallOutcome::Missed},
            &Codec::EncodeSummary, &Codec::DecodeSummary,
            R"({"call_id":"call:1","media_mode":"voice","outcome":"missed"})"),
      RowOf(
          Type::CallSfuAttach,
          CallSfuAttachDetail{"call:1", "12D3KooWHop", "/ip4/192.0.2.1/tcp/4001/p2p/12D3KooWHop", "quote-1", 42},
          &Codec::EncodeSfuAttach, &Codec::DecodeSfuAttach,
          R"({"call_id":"call:1","hop_peer_id":"12D3KooWHop","hop_multiaddr":"/ip4/192.0.2.1/tcp/4001/p2p/12D3KooWHop","quote_id":"quote-1","publisher_stream_id":42})"),
      RowOf(
          Type::CallSfuAttachFailed,
          CallSfuAttachFailedDetail{"call:1", "account:bob", "12D3KooWHop", "timeout", {"12D3KooWR1"}, "report-1"},
          &Codec::EncodeSfuAttachFailed, &Codec::DecodeSfuAttachFailed,
          R"({"call_id":"call:1","identity":"account:bob","failed_hop_peer_id":"12D3KooWHop","error":"timeout","preferred_hop_peer_ids":["12D3KooWR1"],"report_id":"report-1"})"),
      RowOf(
          Type::CallHopRefuse,
          CallHopRefuseDetail{"call:1", "account:bob", "no_shared_hop", "No way to reach the call", "report-1"},
          &Codec::EncodeHopRefuse, &Codec::DecodeHopRefuse,
          R"({"call_id":"call:1","identity":"account:bob","reason":"no_shared_hop","message":"No way to reach the call","in_reply_to":"report-1"})"),
      RowOf(Type::CallVideoRefresh, CallVideoRefreshDetail{"call:1", "account:ann"}, &Codec::EncodeVideoRefresh,
            &Codec::DecodeVideoRefresh, R"({"call_id":"call:1","identity":"account:ann"})"),
      RowOf(Type::CallCircuitR1, CallCircuitR1Detail{"call:1", "12D3KooWR1"}, &Codec::EncodeCircuitR1,
            &Codec::DecodeCircuitR1, R"({"call_id":"call:1","circuit_r1":"12D3KooWR1"})"),
      RowOf(
          Type::CallPunchOffer, CallPunchDetail{"call:1", "epoch-1", 1500, {"/ip4/192.0.2.2/tcp/4001"}, "12D3KooWAnn"},
          &Codec::EncodePunch, &Codec::DecodePunch,
          R"({"call_id":"call:1","epoch_id":"epoch-1","window_ms":1500,"peer_id":"12D3KooWAnn","addrs":["/ip4/192.0.2.2/tcp/4001"]})"),
      RowOf(
          Type::CallPunchAnswer, CallPunchDetail{"call:1", "epoch-1", 2000, {"/ip4/192.0.2.3/tcp/4001"}, "12D3KooWBob"},
          &Codec::EncodePunch, &Codec::DecodePunch,
          R"({"call_id":"call:1","epoch_id":"epoch-1","window_ms":2000,"peer_id":"12D3KooWBob","addrs":["/ip4/192.0.2.3/tcp/4001"]})"),
      RowOf(Type::CallCapsUpdate, CallCapsUpdateDetail{"call:1", "account:bob", kCaps}, &Codec::EncodeCapsUpdate,
            &Codec::DecodeCapsUpdate,
            R"({"call_id":"call:1","identity":"account:bob","caps":{"v":1,"media_relay":true,"mobility":"mobile"}})"),
      RowOf(Type::CallJoinRequest, CallJoinRequestDetail{"call:1", "account:bob", true}, &Codec::EncodeJoinRequest,
            &Codec::DecodeJoinRequest, R"({"call_id":"call:1","identity":"account:bob","any":true})"),
      {Type::CallAnsweredElsewhere, Codec::EncodeAnsweredElsewhere("call:1", false).value(),
       R"({"call_id":"call:1","accepted":false})",
       [](const std::string& bytes) {
         const auto detail = Codec::DecodeAnsweredElsewhere(bytes);
         return detail ? Codec::EncodeAnsweredElsewhere(detail->first, detail->second).value() : std::string();
       }},
      RowOf(Type::CallConnectGiveUp, CallConnectGiveUpDetail{"call:1", "account:ann"}, &Codec::EncodeConnectGiveUp,
            &Codec::DecodeConnectGiveUp, R"({"call_id":"call:1","identity":"account:ann"})"),
      RowOf(Type::CallRemove, CallRemoveDetail{"call:1", "account:eve", 3}, &Codec::EncodeRemove, &Codec::DecodeRemove,
            R"({"call_id":"call:1","identity":"account:eve","n":3})"),
      RowOf(
          Type::CallGroupRelay,
          CallGroupRelayDetail{"call:1", 9, "12D3KooWHop", "/ip4/192.0.2.1/tcp/4001/p2p/12D3KooWHop", "account:ann"},
          &Codec::EncodeGroupRelay, &Codec::DecodeGroupRelay,
          R"({"call_id":"call:1","version":9,"relay":"12D3KooWHop","relay_multiaddr":"/ip4/192.0.2.1/tcp/4001/p2p/12D3KooWHop","owner":"account:ann"})"),
  };
}

constexpr Type kLast = Type::CallGroupRelay;

TEST(CallControlBytesTest, EveryDetailIsWrittenAsItWas) {
  for (const Row& row : Rows()) {
    EXPECT_EQ(row.written, row.bytes) << CallControlTypeToWire(row.type);
  }
}

TEST(CallControlBytesTest, AndReadAsItWasWritten) {
  for (const Row& row : Rows()) {
    EXPECT_EQ(row.again(row.bytes), row.bytes) << CallControlTypeToWire(row.type);
  }
}

TEST(CallControlBytesTest, EveryTypeHasARowAndItsWireName) {
  std::string names;
  for (int type = 0; type <= static_cast<int>(kLast); ++type) {
    const std::string name = CallControlTypeToWire(static_cast<Type>(type));
    names += name + " ";
    EXPECT_EQ(CallControlTypeFromWire(name), static_cast<Type>(type));
    size_t rows = 0;
    for (const Row& row : Rows()) {
      rows += static_cast<int>(row.type) == type ? 1 : 0;
    }
    EXPECT_GE(rows, 1u) << name;
  }
  EXPECT_EQ(names,
            "call_invite call_accept call_decline call_leave call_roster call_media_key call_ended call_summary "
            "call_sfu_attach call_sfu_attach_failed call_hop_refuse call_video_refresh call_circuit_r1 "
            "call_punch_offer call_punch_answer call_caps_update call_join_request call_answered_elsewhere "
            "call_connect_give_up call_remove call_group_relay ");
}

TEST(CallControlBytesTest, ADetailThatDoesNotParseOrNamesNoCallIsRefused) {
  for (const Row& row : Rows()) {
    const std::string name = CallControlTypeToWire(row.type);
    for (const char* bytes : {"", "{", "[]", "7", "{}", R"({"call_id":7})", R"({"identity":"account:bob"})"}) {
      EXPECT_EQ(row.again(bytes), "") << name << " took " << bytes;
    }
  }
}

TEST(CallControlBytesTest, WhatEachTypeCannotDoWithoutIsRefused) {
  EXPECT_FALSE(Codec::DecodeSfuAttach(R"({"call_id":"call:1"})")) << "the relay";
  EXPECT_FALSE(Codec::DecodeCircuitR1(R"({"call_id":"call:1"})")) << "the relay";
  EXPECT_FALSE(Codec::DecodeRemove(R"({"call_id":"call:1"})")) << "who";
  EXPECT_FALSE(Codec::DecodePunch(R"({"call_id":"call:1","epoch_id":"e","window_ms":1})")) << "the addresses";
  EXPECT_FALSE(Codec::DecodePunch(R"({"call_id":"call:1","addrs":["a"]})")) << "the epoch";
  EXPECT_FALSE(Codec::DecodeGroupRelay(R"({"call_id":"call:1","relay":"r","owner":"o"})")) << "the number";
  EXPECT_FALSE(Codec::DecodeAnsweredElsewhere(R"({"call_id":""})"));
}

/** The payload of a system message, as delivery carries it. */
std::string Payload(const Row& row) {
  return Codec::BuildSystemMessage("thread", row.type, "words", row.bytes, "account:ann", "id-1")->payload_json;
}

TEST(CallControlBytesTest, AMessagesPayloadIsTheTypeAndTheDetailAsAString) {
  for (const Row& row : Rows()) {
    Object expected;
    expected.set("control_type", CallControlTypeToWire(row.type));
    expected.set("detail", row.bytes);
    EXPECT_EQ(Payload(row), DumpJson(expected));
  }
  // Outside the macro: MSVC reads the escapes of a raw string in a macro's argument.
  const Row leave{Type::CallLeave, "", R"({"call_id":"call:1"})", {}};
  const std::string payload = R"({"control_type":"call_leave","detail":"{\"call_id\":\"call:1\"}"})";
  EXPECT_EQ(Payload(leave), payload);
}

TEST(CallControlBytesTest, OnlyASystemMessageOfAKnownTypeIsACalls) {
  const Row row = Rows().front();
  ThreadMessage message = Codec::BuildSystemMessage("", row.type, "words", row.bytes, "account:ann").value();
  EXPECT_EQ(Codec::ControlTypeFromMessage(message), row.type);
  EXPECT_FALSE(message.id.empty());
  EXPECT_EQ(message.sender_contact_id, "account:ann");
  EXPECT_EQ(message.text, "words");
  EXPECT_GT(message.timestamp, 0);
  EXPECT_FALSE(message.relay_visible);

  ThreadMessage text = message;
  text.content_type = ChatContentType::Text;
  EXPECT_FALSE(Codec::IsCallControlMessage(text));
  for (const char* payload :
       {"", "{", "{}", R"({"control_type":7,"detail":"{}"})", R"({"control_type":"call_teleport","detail":"{}"})",
        R"({"control_type":"group_invite","detail":"{}"})"}) {
    message.payload_json = payload;
    EXPECT_FALSE(Codec::IsCallControlMessage(message)) << payload;
  }
}

} // namespace
} // namespace pp::calls
