// How a system message is spelled (types/SystemMessage.h): its payload's exact text, the row it makes, what is read
// back, and the options that send it. Its bytes on the wire: tests/system_message_bytes_test.cpp.
#include "delivery/types/SystemMessage.h"

#include "delivery/types/MessageKinds.h"

#include <gtest/gtest.h>

#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

const SystemMessage kLeft{
    .control_type = "call_leave", .detail = R"({"call_id":"call:1"})", .words = "Call ended", .from = "account:alice"};

ThreadMessage Row(const ChatContentType type, const std::string& payload_json) {
  ThreadMessage message;
  message.content_type = type;
  message.payload_json = payload_json;
  return message;
}

TEST(SystemMessage, ThePayloadsTextIsItsTypeAndItsDetailAsAString) {
  // Named outside the macro: MSVC cannot print a raw string that holds a backslash as a macro's argument.
  const std::string payload = R"({"control_type":"call_leave","detail":"{\"call_id\":\"call:1\"}"})";
  EXPECT_EQ(SystemMessageOf(kLeft).payload_json, payload);
}

TEST(SystemMessage, AnEmptyDetailIsStillNamed) {
  const ThreadMessage message = SystemMessageOf({.control_type = "call_leave", .detail = {}, .words = {}, .from = {}});
  EXPECT_EQ(message.payload_json, R"({"control_type":"call_leave","detail":""})");
  EXPECT_EQ(SystemDetailOf(message), std::string());
}

TEST(SystemMessage, TheRowIsALocalSystemLineNotYetSent) {
  const ThreadMessage message = SystemMessageOf(kLeft, "dm:account:bob", "message:7");
  EXPECT_EQ(message.id, "message:7");
  EXPECT_EQ(message.thread_id, "dm:account:bob");
  EXPECT_EQ(message.sender_contact_id, "account:alice");
  EXPECT_EQ(message.content_type, ChatContentType::System);
  EXPECT_EQ(message.text, "Call ended");
  EXPECT_EQ(message.delivery, MessageDelivery::Local);
  EXPECT_FALSE(message.relay_visible);
  EXPECT_GT(message.timestamp, 0);
}

TEST(SystemMessage, EachCopyWithNoIdGivenHasItsOwn) {
  const ThreadMessage first = SystemMessageOf(kLeft);
  const ThreadMessage second = SystemMessageOf(kLeft);
  EXPECT_FALSE(first.id.empty());
  EXPECT_NE(first.id, second.id);
  EXPECT_TRUE(first.thread_id.empty());
}

TEST(SystemMessage, ReadsBackWhatItWasMadeOf) {
  const ThreadMessage message = SystemMessageOf(kLeft);
  EXPECT_EQ(ControlTypeOf(message), kLeft.control_type);
  EXPECT_EQ(SystemDetailOf(message), kLeft.detail);
}

TEST(SystemMessage, NoDetailIsReadFromWhatHoldsNone) {
  EXPECT_EQ(SystemDetailOf(Row(ChatContentType::System, "")), std::nullopt);
  EXPECT_EQ(SystemDetailOf(Row(ChatContentType::System, "{")), std::nullopt);
  EXPECT_EQ(SystemDetailOf(Row(ChatContentType::System, R"({"control_type":"call_leave"})")), std::nullopt);
  EXPECT_EQ(SystemDetailOf(Row(ChatContentType::System, R"({"detail":{"call_id":"call:1"}})")), std::nullopt);
  // Another content type's payload may have a key of the same name.
  EXPECT_EQ(SystemDetailOf(Row(ChatContentType::Text, R"({"detail":"words"})")), std::nullopt);
}

TEST(SystemMessage, TheSendCarriesItsPayloadAndItsOwnersWake) {
  const ThreadMessage message = SystemMessageOf(kLeft);
  for (const bool wake : {false, true}) {
    const SendRelayOptions options = SystemLineOptions(message, wake);
    EXPECT_EQ(options.content_type, ChatContentType::System);
    EXPECT_EQ(options.payload_json, message.payload_json);
    EXPECT_EQ(options.generation, "system");
    EXPECT_EQ(options.wake, wake);
  }
}

} // namespace
} // namespace pp::delivery
