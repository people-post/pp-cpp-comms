// The envelope's signed entry that names the sender's newest card: its bytes, its range, and where signing puts it.
#include "delivery/SenderCardEntry.h"

#include "delivery/ControlLaneEnvelope.h"
#include "delivery/EnvelopeSigner.h"
#include "delivery/types/MessagingJson.h"
#include "core/people/tests/TestAccount.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

constexpr int64_t kCardAt = 1'762'646'400'000;
constexpr int64_t kLast = std::numeric_limits<int64_t>::max();

pp::ExtArea Area(std::vector<pp::ExtArea::Entry> entries) {
  return pp::ExtArea::FromEntries(std::move(entries)).value();
}

TEST(SenderCardEntryTest, TheCardsTimeIsEightBytesUnderItsType) {
  const pp::ExtArea ext = WithSenderCard({}, kCardAt).value();
  const std::vector<uint8_t> expected = {0x00, 0x0a, 0x00, 0x00, 0x00, 0x08, 0x00,
                                         0x00, 0x01, 0x9a, 0x65, 0xe9, 0x9c, 0x00};
  EXPECT_EQ(ext.EncodeEntries(), expected);
  EXPECT_EQ(SenderCardOf(ext), std::optional<int64_t>(kCardAt));
}

TEST(SenderCardEntryTest, ATimeNoCardHasIsNotWrittenAndNotRead) {
  for (const int64_t at : {int64_t{1}, kLast}) {
    EXPECT_EQ(SenderCardOf(WithSenderCard({}, at).value()), std::optional<int64_t>(at));
  }
  for (const int64_t at : {int64_t{0}, int64_t{-1}, std::numeric_limits<int64_t>::min()}) {
    EXPECT_TRUE(WithSenderCard({}, at).value().empty()) << at;
  }
  const std::vector<std::vector<uint8_t>> unread = {
      {},
      {1},
      {0, 0, 0, 0, 0, 0, 1},
      {0, 0, 0, 0, 0, 0, 0, 0, 1},
      {0, 0, 0, 0, 0, 0, 0, 0},
      {0x80, 0, 0, 0, 0, 0, 0, 0}, // one over the most
      {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
  };
  for (const std::vector<uint8_t>& value : unread) {
    EXPECT_FALSE(SenderCardOf(Area({{.type = kExtSenderCard, .value = value}}))) << value.size();
  }
  EXPECT_FALSE(SenderCardOf({}));
}

TEST(SenderCardEntryTest, TheOtherEntriesStayAndAnEarlierOneIsReplaced) {
  const pp::ExtArea before = Area({{.type = 0x0101, .value = {7}}, {.type = kExtSenderCard, .value = {1, 2}}});
  const pp::ExtArea after = WithSenderCard(before, kCardAt).value();
  ASSERT_EQ(after.entries().size(), 2u);
  ASSERT_TRUE(after.Find(0x0101));
  EXPECT_EQ(after.Find(0x0101)->value, std::vector<uint8_t>{7});
  EXPECT_EQ(SenderCardOf(after), std::optional<int64_t>(kCardAt));
  const pp::ExtArea full = Area({{.type = 0x0101, .value = std::vector<uint8_t>(4090)}});
  EXPECT_FALSE(WithSenderCard(full, kCardAt)) << "no room is an error, never an entry left out unsaid";
}

TEST(SenderCardEntryTest, SigningAnEnvelopeThatSaysItsCardSignsThatToo) {
  const test::TestDevice device = test::NamedDevice("sender-card-entry-test");
  RelayEnvelope envelope;
  envelope.message_id = "sender-card-entry-test-1";
  envelope.sender_contact_id = "account:someone";
  envelope.sender_device = device.peer_id;
  envelope.route.kind = kRelayRouteControl;
  envelope.route.channel = ThreadChannel::E2ePublic;
  envelope.timestamp = kCardAt + 5;
  envelope.body.e2e.copies = {RelayCopy{
      .payload_b64 = Base64Encode(WriteTypedBlob(pp::crypto::BlobKind::kAeadSealed, ByteVector(48, 0x5a)).value())}};
  const auto sign = [&](const std::vector<uint8_t>& bytes) { return device.Sign(bytes); };
  ASSERT_TRUE(EnvelopeSigner::Sign(envelope, sign));
  EXPECT_TRUE(envelope.ext.empty()) << "it says none";

  envelope.body.e2e.sender_card_at = kCardAt;
  ASSERT_TRUE(EnvelopeSigner::Sign(envelope, sign));
  const std::string key = device.Entry().signing_public_key_b64;
  auto read = ParseRelayEnvelope(RelayEnvelopeToJson(envelope));
  ASSERT_TRUE(read) << read.error().message;
  EXPECT_EQ(SenderCardOf(read->ext), std::optional<int64_t>(kCardAt));
  EXPECT_TRUE(EnvelopeSigner::Receive(*read, key).accepted());

  RelayEnvelope beside = *read; // beside the signature: changing it changes nothing that is signed
  beside.body.e2e.sender_card_at = kCardAt + 1;
  EXPECT_TRUE(EnvelopeSigner::Receive(beside, key).accepted());
  EXPECT_EQ(SenderCardOf(beside.ext), std::optional<int64_t>(kCardAt));
  RelayEnvelope changed = *read;
  changed.ext = WithSenderCard(changed.ext, kCardAt + 1).value();
  EXPECT_EQ(EnvelopeSigner::Receive(changed, key).verdict, SignedVerdict::Forged);
}

// A lane message names the card whether the card itself goes with it or not.
TEST(SenderCardEntryTest, ALaneMessageWithoutTheCardNamesIt) {
  const test::TestDevice device = test::NamedDevice("sender-card-entry-test");
  ThreadMessage control;
  control.id = "sender-card-entry-test-2";
  control.content_type = ChatContentType::System;
  control.text = "signal";
  control.payload_json = R"({"control_type":"test_signal","detail":"{}"})";
  control.timestamp = kCardAt + 5;
  ControlLaneSendParams params;
  params.sender_account_id = "account:someone";
  params.peer_account_id = "account:another";
  params.copies = {ControlLaneCopy{.master_psk = ByteVector(32, 0x5a)}};
  params.sender_device = device.peer_id;
  params.order_key = 1;
  const auto build = [&] {
    return BuildControlLaneEnvelope(params, control,
                                    [&](const std::vector<uint8_t>& bytes) { return device.Sign(bytes); });
  };
  const auto none = build();
  ASSERT_TRUE(none) << none.error().message;
  EXPECT_TRUE(none->ext.empty()) << "no card held, none named";

  params.sender_card_at = kCardAt;
  const auto named = build();
  ASSERT_TRUE(named) << named.error().message;
  EXPECT_FALSE(named->body.e2e.sender_card);
  EXPECT_EQ(SenderCardOf(named->ext), std::optional<int64_t>(kCardAt));
  EXPECT_TRUE(EnvelopeSigner::Receive(*named, device.Entry().signing_public_key_b64).accepted());
}

} // namespace
} // namespace pp::delivery
