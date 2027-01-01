// A received envelope's sender check: signed by a device its account card lists — the kept card, or a newer one riding
// the envelope — and the card hooks it calls on the way. The receive pipeline's tests cover it in place.
#include "delivery/InboundSender.h"

#include "delivery/EnvelopeSigner.h"
#include "delivery/InboundCopy.h"
#include "core/people/tests/TestAccount.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <tuple>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

const test::TestAccount& Sender() {
  static const test::TestAccount account = test::TestAccount::Make();
  return account;
}

/** A control-lane envelope from `Sender()`, its account copy, signed by `device`; under the card of `card_at`, if set. */
RelayEnvelope SignedBy(const test::TestDevice& device, const std::optional<int64_t> card_at = std::nullopt) {
  RelayEnvelope envelope;
  envelope.message_id = "inbound-sender-test-1";
  envelope.sender_contact_id = Sender().account_id;
  envelope.sender_device = device.peer_id;
  envelope.route.kind = kRelayRouteControl;
  envelope.route.channel = ThreadChannel::E2ePublic;
  envelope.timestamp = 1'762'646'400'000;
  envelope.body.e2e.copies = {RelayCopy{
      .payload_b64 = Base64Encode(WriteTypedBlob(pp::crypto::BlobKind::kAeadSealed, ByteVector(48, 0x5a)).value())}};
  envelope.body.e2e.sender_card_at = card_at;
  EXPECT_TRUE(EnvelopeSigner::Sign(envelope, [&](const std::vector<uint8_t>& bytes) { return device.Sign(bytes); }));
  return envelope;
}

AccountCardLookup Kept(std::optional<AccountCard> card) {
  return [card = std::move(card)](const std::string& account) -> std::optional<AccountCard> {
    return card && card->keys.account_id == account ? card : std::nullopt;
  };
}

TEST(InboundSenderTest, ADeviceOnTheKeptCardVerifies) {
  const InboundSender sender(Kept(Sender().DeviceCard(3)));
  const RelayEnvelope envelope = SignedBy(Sender().device);
  const SenderSignatureCheck check = sender.Check(envelope, InboundTargetFromEnvelope(envelope));
  EXPECT_EQ(check.result, SenderSignatureCheck::Result::Verified) << check.error;
  EXPECT_EQ(check.card_at, std::optional<int64_t>(3));
  EXPECT_FALSE(check.card_carried);
  auto verified = sender.Verify(envelope, InboundTargetFromEnvelope(envelope));
  ASSERT_TRUE(verified);
  EXPECT_TRUE(*verified);
}

TEST(InboundSenderTest, AnEnvelopeChangedAfterItWasSignedIsAMismatch) {
  const InboundSender sender(Kept(Sender().DeviceCard()));
  RelayEnvelope envelope = SignedBy(Sender().device);
  envelope.message_id = "inbound-sender-test-2";
  EXPECT_EQ(sender.Check(envelope, InboundTargetFromEnvelope(envelope)).result, SenderSignatureCheck::Result::Mismatch);
  auto verified = sender.Verify(envelope, InboundTargetFromEnvelope(envelope));
  ASSERT_TRUE(verified);
  EXPECT_FALSE(*verified);
}

TEST(InboundSenderTest, WithNoCardKeptTheSendingDeviceIsAskedForIt) {
  InboundSender sender(Kept(std::nullopt));
  std::vector<std::tuple<std::string, std::string, int64_t>> asked;
  sender.SetOnUnknownSenderDevice([&](const std::string& account, const std::string& device, const int64_t at) {
    asked.emplace_back(account, device, at);
  });
  RelayEnvelope envelope = SignedBy(Sender().device);
  envelope.body.e2e.sender_card_at = 7; // not signed: it only says which card to ask for
  const SenderSignatureCheck check = sender.Check(envelope, InboundTargetFromEnvelope(envelope));
  EXPECT_EQ(check.result, SenderSignatureCheck::Result::NoCard);
  EXPECT_FALSE(check.card_at);
  ASSERT_EQ(asked.size(), 1u);
  EXPECT_EQ(asked[0], std::make_tuple(Sender().account_id, Sender().device.peer_id, int64_t{7}));
  EXPECT_FALSE(sender.Verify(envelope, InboundTargetFromEnvelope(envelope)));
}

TEST(InboundSenderTest, ADeviceTheKeptCardDoesNotListIsNotCheckedWithAnother) {
  const InboundSender sender(Kept(Sender().DeviceCard(4)));
  const RelayEnvelope envelope = SignedBy(test::NamedDevice("inbound-sender-linked-since"));
  const SenderSignatureCheck check = sender.Check(envelope, InboundTargetFromEnvelope(envelope));
  EXPECT_EQ(check.result, SenderSignatureCheck::Result::DeviceNotOnCard);
  EXPECT_EQ(check.card_at, std::optional<int64_t>(4));
}

TEST(InboundSenderTest, ANewerCardRidingTheEnvelopeSpeaksForTheSenderAndIsKeptOnceItVerifies) {
  InboundSender sender(Kept(std::nullopt));
  std::vector<int64_t> kept;
  sender.SetOnSenderCard([&](const AccountCard& card) { kept.push_back(card.issued_at); });
  RelayEnvelope envelope = SignedBy(Sender().device);
  envelope.body.e2e.sender_card = AccountCardToJson(Sender().DeviceCard(5));
  const SenderSignatureCheck check = sender.Check(envelope, InboundTargetFromEnvelope(envelope));
  EXPECT_EQ(check.result, SenderSignatureCheck::Result::Verified) << check.error;
  EXPECT_TRUE(check.card_carried);
  EXPECT_FALSE(check.carried_refused);
  EXPECT_EQ(kept, std::vector<int64_t>{5});

  envelope.message_id = "inbound-sender-test-3"; // the signature no longer verifies: the card is not kept
  kept.clear();
  EXPECT_EQ(sender.Check(envelope, InboundTargetFromEnvelope(envelope)).result, SenderSignatureCheck::Result::Mismatch);
  EXPECT_TRUE(kept.empty());
}

TEST(InboundSenderTest, ACarriedCardOlderThanTheFloorDoesNotSpeakForTheSender) {
  InboundSender sender(Kept(std::nullopt));
  sender.SetAccountCardFloor([](const std::string&) { return int64_t{10}; });
  RelayEnvelope envelope = SignedBy(Sender().device);
  envelope.body.e2e.sender_card = AccountCardToJson(Sender().DeviceCard(5));
  const SenderSignatureCheck check = sender.Check(envelope, InboundTargetFromEnvelope(envelope));
  EXPECT_EQ(check.result, SenderSignatureCheck::Result::NoCard);
  EXPECT_TRUE(check.carried_refused);
}

TEST(InboundSenderTest, OtherRecordsCardsGoToTheSameHooksAndNoHookIsNoCall) {
  InboundSender sender(Kept(std::nullopt));
  sender.KeepCard(Sender().DeviceCard()); // no hook set: nothing happens
  sender.AskForCard(Sender().account_id, Sender().device.peer_id, 1);
  std::vector<std::string> calls;
  sender.SetOnSenderCard([&](const AccountCard& card) { calls.push_back("keep " + card.keys.account_id); });
  sender.SetOnUnknownSenderDevice(
      [&](const std::string& account, const std::string&, int64_t) { calls.push_back("ask " + account); });
  sender.KeepCard(Sender().DeviceCard());
  sender.AskForCard(Sender().account_id, Sender().device.peer_id, 1);
  EXPECT_EQ(calls, (std::vector<std::string>{"keep " + Sender().account_id, "ask " + Sender().account_id}));
}

/** What the proofs' keeper was told, in the order of `calls`; `proven` is its answer for every device. */
DeviceProofs Recording(std::vector<std::string>& calls, const bool& proven) {
  return {.proven = [&proven](const std::string&, const std::string&) { return proven; },
          .prove =
              [&calls](const std::string& account, const std::string& device, const DeviceProof& proof) {
                calls.push_back("proven " + account + " " + device + " " + std::to_string(proof.signed_at) +
                                (proof.card_issued_at ? " under " + std::to_string(*proof.card_issued_at) : ""));
              }};
}

TEST(InboundSenderTest, AVerifiedEnvelopeProvesItsDeviceOnceTheCardItCarriedIsKept) {
  InboundSender sender(Kept(std::nullopt));
  std::vector<std::string> calls;
  const bool proven = false;
  sender.SetOnSenderCard([&](const AccountCard&) { calls.emplace_back("kept"); });
  sender.SetDeviceProofs(Recording(calls, proven));
  RelayEnvelope envelope = SignedBy(Sender().device);
  envelope.body.e2e.sender_card = AccountCardToJson(Sender().DeviceCard(5));
  const std::string proof =
      "proven " + Sender().account_id + " " + Sender().device.peer_id + " " + std::to_string(envelope.timestamp);
  ASSERT_EQ(sender.Check(envelope, InboundTargetFromEnvelope(envelope)).result, SenderSignatureCheck::Result::Verified);
  EXPECT_EQ(calls, (std::vector<std::string>{"kept", proof}));

  calls.clear();
  envelope.message_id = "inbound-sender-test-3"; // the signature no longer verifies
  EXPECT_EQ(sender.Check(envelope, InboundTargetFromEnvelope(envelope)).result, SenderSignatureCheck::Result::Mismatch);
  EXPECT_TRUE(calls.empty());
}

TEST(InboundSenderTest, AProofNamesTheCardItsDeviceSignedUnder) {
  InboundSender sender(Kept(Sender().DeviceCard(5)));
  std::vector<std::string> calls;
  const bool proven = false;
  sender.SetDeviceProofs(Recording(calls, proven));
  const RelayEnvelope envelope = SignedBy(Sender().device, 5);
  const std::string proof = "proven " + Sender().account_id + " " + Sender().device.peer_id + " " +
                            std::to_string(envelope.timestamp) + " under 5";
  ASSERT_EQ(sender.Check(envelope, InboundTargetFromEnvelope(envelope)).result, SenderSignatureCheck::Result::Verified);
  sender.NoteProof(envelope);
  EXPECT_EQ(calls, (std::vector<std::string>{proof, proof})) << "on both ways a proof is noted";
}

TEST(InboundSenderTest, ANewerCardIsAskedForByWhatTheDeviceSigned) {
  InboundSender sender(Kept(Sender().DeviceCard(5)));
  std::vector<int64_t> asked;
  sender.SetOnSenderCardVersion(
      [&](const std::string&, const std::string&, const int64_t issued_at) { asked.push_back(issued_at); });
  const auto check = [&](const RelayEnvelope& envelope) {
    asked.clear();
    EXPECT_EQ(sender.Check(envelope, InboundTargetFromEnvelope(envelope)).result,
              SenderSignatureCheck::Result::Verified);
    return asked;
  };
  RelayEnvelope envelope = SignedBy(Sender().device, 7);
  EXPECT_EQ(check(envelope), std::vector<int64_t>{7});
  for (const std::optional<int64_t> beside : {std::optional<int64_t>{}, std::optional<int64_t>{5}, {9}}) {
    envelope.body.e2e.sender_card_at = beside;
    EXPECT_EQ(check(envelope), std::vector<int64_t>{7}) << "what is beside the signature does not count then";
  }
  envelope = SignedBy(Sender().device, 5);
  envelope.body.e2e.sender_card_at = 9;
  EXPECT_TRUE(check(envelope).empty());
  envelope = SignedBy(Sender().device);
  envelope.body.e2e.sender_card_at = 9;
  EXPECT_EQ(check(envelope), std::vector<int64_t>{9}) << "nothing signed: what is beside it says so";
}

TEST(InboundSenderTest, AnUnknownDevicesCardIsAskedForByTheEntryFirst) {
  InboundSender sender([](const std::string&) { return std::optional<AccountCard>{}; });
  std::vector<int64_t> asked;
  sender.SetOnUnknownSenderDevice(
      [&](const std::string&, const std::string&, const int64_t issued_at) { asked.push_back(issued_at); });
  const auto check = [&](const RelayEnvelope& envelope) {
    asked.clear();
    EXPECT_EQ(sender.Check(envelope, InboundTargetFromEnvelope(envelope)).result, SenderSignatureCheck::Result::NoCard);
    return asked;
  };
  RelayEnvelope envelope = SignedBy(Sender().device, 7);
  for (const std::optional<int64_t> beside : {std::optional<int64_t>{}, std::optional<int64_t>{5}, {9}}) {
    envelope.body.e2e.sender_card_at = beside;
    EXPECT_EQ(check(envelope), std::vector<int64_t>{7}) << "the entry's number goes before the field's";
  }
  envelope = SignedBy(Sender().device);
  EXPECT_TRUE(check(envelope).empty()) << "neither says a card";
  envelope.body.e2e.sender_card_at = 9;
  EXPECT_EQ(check(envelope), std::vector<int64_t>{9}) << "no entry: the field says so";
}

TEST(InboundSenderTest, TheSenderCheckedIsTheOneTheEnvelopeNames) {
  // Another account whose card lists the device too.
  const test::TestAccount other = test::TestAccount::Make();
  AccountCard card = other.DeviceCard(3);
  card.devices.push_back(Sender().device.Entry());
  card = SignAccountCard(card, [&](const ByteVector& bytes) { return other.Sign(bytes); }).value();
  int lookups = 0;
  InboundSender sender([&](const std::string&) {
    ++lookups;
    return std::optional<AccountCard>(card);
  });
  std::vector<std::string> calls;
  const bool proven = false;
  sender.SetOnSenderCard([&](const AccountCard&) { calls.emplace_back("kept"); });
  sender.SetDeviceProofs(Recording(calls, proven));
  RelayEnvelope envelope = SignedBy(Sender().device);
  DirectChatTarget target = InboundTargetFromEnvelope(envelope);
  target.peer_identity_value = other.account_id;

  EXPECT_EQ(sender.Check(envelope, target).result, SenderSignatureCheck::Result::Invalid);
  EXPECT_FALSE(sender.Verify(envelope, target));
  AccountCard newer = other.DeviceCard(5);
  newer.devices = card.devices;
  newer = SignAccountCard(newer, [&](const ByteVector& bytes) { return other.Sign(bytes); }).value();
  envelope.body.e2e.sender_card = AccountCardToJson(newer);
  EXPECT_EQ(sender.Check(envelope, target).result, SenderSignatureCheck::Result::Invalid);
  EXPECT_TRUE(calls.empty());
  EXPECT_EQ(lookups, 0);
}

TEST(InboundSenderTest, AProofAloneChecksWithTheKeptCardAndRunsNoHook) {
  std::optional<AccountCard> kept;
  int lookups = 0;
  InboundSender sender([&](const std::string&) {
    ++lookups;
    return kept;
  });
  std::vector<std::string> calls;
  bool proven = false;
  sender.SetOnSenderCard([&](const AccountCard&) { calls.emplace_back("kept"); });
  sender.SetOnSenderCardVersion([&](const std::string&, const std::string&, int64_t) { calls.emplace_back("newer"); });
  sender.SetOnUnknownSenderDevice([&](const std::string&, const std::string&, int64_t) { calls.emplace_back("ask"); });
  sender.SetOnUnreadableSenderCard([&](const std::string&) { calls.emplace_back("unreadable"); });
  RelayEnvelope envelope = SignedBy(Sender().device);
  envelope.body.e2e.sender_card = AccountCardToJson(Sender().DeviceCard(5));
  envelope.body.e2e.sender_card_at = 9;
  sender.NoteProof(envelope); // no keeper: nothing happens
  sender.SetDeviceProofs(Recording(calls, proven));

  sender.NoteProof(envelope);
  EXPECT_TRUE(calls.empty()) << "no card kept, and the one it carries does not count";
  kept = Sender().DeviceCard(3);
  sender.NoteProof(envelope);
  EXPECT_EQ(calls, (std::vector<std::string>{"proven " + Sender().account_id + " " + Sender().device.peer_id + " " +
                                             std::to_string(envelope.timestamp)}));

  calls.clear();
  RelayEnvelope changed = envelope;
  changed.message_id = "inbound-sender-test-4";
  sender.NoteProof(changed);
  EXPECT_TRUE(calls.empty()) << "a signature that does not verify";
  proven = true;
  lookups = 0;
  sender.NoteProof(envelope);
  EXPECT_TRUE(calls.empty() && lookups == 0) << "a device proven already is not checked again";
}

} // namespace
} // namespace pp::delivery
