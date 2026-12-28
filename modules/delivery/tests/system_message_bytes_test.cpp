// A system message's bytes on the wire (ChatPayload v1): what a message made by types/SystemMessage.h is sent as, and
// read back from. Released bytes: they never change.
#include "delivery/ChatPayloadCodec.h"
#include "delivery/types/MessageKinds.h"
#include "delivery/types/SystemMessage.h"

#include "core/crypto/CryptoUtil.h"

#include <gtest/gtest.h>

#include <string>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

const SystemMessage kLeft{
    .control_type = "call_leave", .detail = R"({"call_id":"call:1"})", .words = "Call ended", .from = "account:alice"};

/** Each string is its length (8 bytes, big-endian) and its UTF-8 bytes. */
constexpr const char* kLeftHex =
    "0101"                                                      // payload version 1, content type 1
    "000000000000000a43616c6c20656e646564"                      // the words
    "01"                                                        // sub-version 1
    "000000000000000a63616c6c5f6c65617665"                      // the control type
    "00000000000000147b2263616c6c5f6964223a2263616c6c3a31227d"; // the detail

TEST(SystemMessageBytes, AreTheReleasedOnes) {
  const auto bytes = ChatPayloadCodec::EncodeToRow(SystemMessageOf(kLeft));
  ASSERT_TRUE(bytes);
  EXPECT_EQ(BytesToHex(*bytes), kLeftHex);
}

TEST(SystemMessageBytes, ReadBackAsTheMessageTheyWereMadeOf) {
  const auto bytes = HexToBytes(kLeftHex);
  ASSERT_TRUE(bytes);
  const auto message = ChatPayloadCodec::DecodeToMessageFields(*bytes);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->content_type, ChatContentType::System);
  EXPECT_EQ(message->text, kLeft.words);
  EXPECT_EQ(ControlTypeOf(*message), kLeft.control_type);
  EXPECT_EQ(SystemDetailOf(*message), kLeft.detail);
  EXPECT_EQ(message->payload_json, SystemMessageOf(kLeft).payload_json);
}

} // namespace
} // namespace pp::delivery
