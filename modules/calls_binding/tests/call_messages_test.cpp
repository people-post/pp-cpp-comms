// A call's control as the records' message: its payload byte for byte (the rows calls' own test holds), what is one of a
// call's and what is not, and the summary a message is.
#include "calls_binding/CallMessages.h"

#include "calls/CallControlCodec.h"
#include "calls/testing/CallControlRows.h"
#include "common/ValueJson.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include "calls_binding/types/Names.h"

namespace pp::calls_binding {
namespace {

using calls::CallControl;
using calls::CallControlType;
using calls::CallMediaMode;
using calls::CallOutcome;
using calls::CallSummaryDetail;
using calls::CallSummaryRow;
using calls::control_rows::Row;
using calls::control_rows::Rows;
using delivery::ChatContentType;
using delivery::ThreadMessage;

constexpr const char* kUs = delivery::kLocalSelfContactId;

CallControl ControlOf(const Row& row) {
  return {.type = row.type, .detail_json = row.bytes, .words = "words", .from = "account:ann"};
}

TEST(CallMessagesTest, AMessagesPayloadIsTheTypeAndTheDetailAsAString) {
  for (const Row& row : Rows()) {
    Object expected;
    expected.set("control_type", calls::CallControlTypeToWire(row.type));
    expected.set("detail", row.bytes);
    EXPECT_EQ(CallMessageOf(ControlOf(row)).payload_json, DumpJson(expected));
  }
  // Outside the macro: MSVC reads the escapes of a raw string in a macro's argument.
  const CallControl leave{.type = CallControlType::CallLeave, .detail_json = R"({"call_id":"call:1"})"};
  const std::string payload = R"({"control_type":"call_leave","detail":"{\"call_id\":\"call:1\"}"})";
  EXPECT_EQ(CallMessageOf(leave).payload_json, payload);
}

TEST(CallMessagesTest, AndIsReadBackAsItWasWritten) {
  for (const Row& row : Rows()) {
    const ThreadMessage message = CallMessageOf(ControlOf(row));
    EXPECT_EQ(CallControlTypeOf(message), row.type);
    EXPECT_EQ(CallDetailOf(message), row.bytes);
  }
}

TEST(CallMessagesTest, TheMessageSaysWhoseItIsAndIsInNoChat) {
  const ThreadMessage message = CallMessageOf(ControlOf(Rows().front()));
  EXPECT_EQ(message.content_type, ChatContentType::System);
  EXPECT_EQ(message.sender_contact_id, "account:ann");
  EXPECT_EQ(message.text, "words");
  EXPECT_TRUE(message.thread_id.empty());
  EXPECT_FALSE(message.id.empty());
  EXPECT_NE(message.id, CallMessageOf(ControlOf(Rows().front())).id) << "each copy its own";
  EXPECT_GT(message.timestamp, 0);
  EXPECT_EQ(message.delivery, delivery::MessageDelivery::Local);
  EXPECT_FALSE(message.relay_visible);
  const ThreadMessage placed = CallMessageOf(ControlOf(Rows().front()), "thread", "id-1");
  EXPECT_EQ(placed.thread_id, "thread");
  EXPECT_EQ(placed.id, "id-1");
}

TEST(CallMessagesTest, OnlyASystemMessageOfAKnownTypeIsACalls) {
  ThreadMessage message = CallMessageOf(ControlOf(Rows().front()));
  ThreadMessage text = message;
  text.content_type = ChatContentType::Text;
  EXPECT_FALSE(CallControlTypeOf(text));
  for (const char* payload :
       {"", "{", "{}", R"({"control_type":7,"detail":"{}"})", R"({"control_type":"call_teleport","detail":"{}"})",
        R"({"control_type":"group_invite","detail":"{}"})"}) {
    message.payload_json = payload;
    EXPECT_FALSE(CallControlTypeOf(message)) << payload;
  }
  for (const char* payload :
       {"", "{", R"({"control_type":"call_leave"})", R"({"control_type":"call_leave","detail":{}})"}) {
    message.payload_json = payload;
    EXPECT_FALSE(CallDetailOf(message)) << payload;
  }
}

ThreadMessage Summary(const std::string& sender, const CallOutcome outcome, const std::optional<int64_t> duration_ms) {
  CallSummaryDetail detail;
  detail.call_id = "call:row";
  detail.media_mode = CallMediaMode::Voice;
  detail.outcome = outcome;
  detail.duration_ms = duration_ms;
  return CallMessageOf({.type = CallControlType::CallSummary,
                        .detail_json = calls::CallControlCodec::EncodeSummary(detail).value(),
                        .words = "Voice call",
                        .from = sender});
}

TEST(CallMessagesTest, ASummarysRowAndLineAreItsReadersSide) {
  using Outcome = CallSummaryRow::Outcome;
  const ThreadMessage ours = Summary(kUs, CallOutcome::Missed, std::nullopt);
  const ThreadMessage theirs = Summary("account:peer", CallOutcome::Missed, std::nullopt);
  ASSERT_TRUE(CallSummaryRowOf(ours) && CallSummaryRowOf(theirs));
  EXPECT_TRUE(CallSummaryRowOf(ours)->ours);
  EXPECT_EQ(CallSummaryRowOf(ours)->outcome, Outcome::NoAnswer);
  EXPECT_FALSE(CallSummaryRowOf(theirs)->ours);
  EXPECT_EQ(CallSummaryRowOf(theirs)->outcome, Outcome::Missed);
  EXPECT_EQ(CallSummaryLineOf(ours), calls::CallSummaryLine(*CallSummaryOf(ours), true));
  EXPECT_EQ(CallSummaryLineOf(theirs), calls::CallSummaryLine(*CallSummaryOf(theirs), false));
  EXPECT_NE(CallSummaryLineOf(ours), CallSummaryLineOf(theirs));
}

TEST(CallMessagesTest, AMissedCallIsNewsToWhoeverDidNotStartIt) {
  for (const CallOutcome outcome : {CallOutcome::Completed, CallOutcome::Missed, CallOutcome::Cancelled,
                                    CallOutcome::Declined, CallOutcome::Failed}) {
    const bool missed = outcome != CallOutcome::Completed && outcome != CallOutcome::Declined;
    EXPECT_EQ(CallSummaryIsNews(Summary("account:peer", outcome, std::nullopt)), missed) << static_cast<int>(outcome);
    EXPECT_FALSE(CallSummaryIsNews(Summary(kUs, outcome, std::nullopt))) << "our own call is no news to us";
  }
}

TEST(CallMessagesTest, WhatIsNoSummaryIsDrawnAsNone) {
  ThreadMessage plain;
  plain.content_type = ChatContentType::Text;
  plain.text = "hello";
  ThreadMessage unreadable = Summary("account:peer", CallOutcome::Missed, std::nullopt);
  unreadable.payload_json = R"({"control_type":"call_summary","detail":"{"})";
  ThreadMessage bare = unreadable;
  bare.payload_json = R"({"control_type":"call_summary"})";
  for (const ThreadMessage& message : {plain, unreadable, bare, CallMessageOf(ControlOf(Rows().front()))}) {
    EXPECT_FALSE(CallSummaryOf(message)) << message.payload_json;
    EXPECT_FALSE(CallSummaryRowOf(message)) << message.payload_json;
    EXPECT_FALSE(CallSummaryLineOf(message)) << message.payload_json;
    EXPECT_FALSE(CallSummaryIsNews(message)) << message.payload_json;
  }
}

} // namespace
} // namespace pp::calls_binding
