#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"
#include "conversation/E2eIngestClassifier.h"
#include "delivery/CanonicalAad.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "delivery/SessionKeyDeriver.h"
#include "core/crypto/EncryptedPayload.h"
#include "core/crypto/MessageCipher.h"
#include "delivery/EnvelopeSigner.h"
#include "core/people/PeerSigningKeyStore.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "core/crypto/MlDsa.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "messaging/RelayReceivePipeline.h"
#include "messaging/testing/TestAccount.h"

#include <filesystem>
#include <gtest/gtest.h>
#include "messaging/types/Names.h"

namespace {

using namespace pp::messaging;

ByteVector TestMasterPsk() {
  const auto bytes = HexToBytes("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
  EXPECT_TRUE(bytes);
  return *bytes;
}

ByteVector TestDek() {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(0xa0 + i);
  }
  return dek;
}

void InstallTestPsk(InMemoryPeerSessions& psk_store, const Thread& thread) {
  PeerSessionRecord record;
  record.key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(thread));
  record.session_epoch = 1;
  record.master_psk_b64 = Base64Encode(TestMasterPsk());
  record.psk_verified_at = 1;
  ASSERT_TRUE(static_cast<bool>(psk_store.Save(record)));
}

TEST(E2eRelayCryptoTest, EncryptDecryptRoundTrip) {
  const std::filesystem::path data_dir = std::filesystem::temp_directory_path() / "pp_comms_e2e_relay_crypto";
  std::filesystem::remove_all(data_dir);
  InMemoryConversationStore store;
  InMemoryPeerSessions psk_store(store);
  ASSERT_TRUE(static_cast<bool>(store.SetDek(TestDek())));
  ASSERT_TRUE(static_cast<bool>(psk_store.SetDek(TestDek())));

  DirectChatTarget target;
  target.peer_identity_kind = "account";
  target.peer_identity_value = "account:bob";
  target.channel = ThreadChannel::E2e;
  auto thread = store.FindOrCreateDirectThread(target, "contact-bob", "Bob");
  ASSERT_TRUE(static_cast<bool>(thread));
  InstallTestPsk(psk_store, *thread);

  RelayEnvelope envelope;
  envelope.envelope_version = kRelayEnvelopeVersion;
  envelope.message_id = "660e8400-e29b-41d4-a716-446655440001";
  envelope.sender_contact_id = "account:alice";
  envelope.route.kind = "direct";
  envelope.route.channel = ThreadChannel::E2e;
  envelope.sender_seq = 42;
  envelope.session_epoch = 1;
  envelope.timestamp = 1719662400456;

  E2eEncryptParams params;
  params.text = "Hello";
  params.channel = CryptoChannel::E2e;
  params.peer_contact_id = "account:local";
  params.sender_contact_id = "account:alice";
  params.message_id = envelope.message_id;
  params.sender_seq = envelope.sender_seq;
  params.session_epoch = envelope.session_epoch;
  params.timestamp = envelope.timestamp;

  auto payload_b64 = E2eRelayPayloadCodec::EncryptText(params, TestMasterPsk());
  ASSERT_TRUE(static_cast<bool>(payload_b64));
  envelope.body.e2e.payload_b64 = *payload_b64;

  const RelayCopy copy{.session_epoch = envelope.session_epoch,
                       .sender_seq = envelope.sender_seq,
                       .payload_b64 = envelope.body.e2e.payload_b64};
  auto body_hash = EnvelopeSigner::CopyHash(copy);
  ASSERT_TRUE(static_cast<bool>(body_hash));
  auto body_hash_again = EnvelopeSigner::CopyHash(copy);
  ASSERT_TRUE(static_cast<bool>(body_hash_again));
  EXPECT_EQ(*body_hash, *body_hash_again);

  const PeerSessionKey target_key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(*thread));
  auto decrypted = E2eRelayPayloadCodec::DecryptEnvelope(envelope, "account:local", target_key, psk_store);
  ASSERT_TRUE(static_cast<bool>(decrypted));
  EXPECT_EQ(decrypted->text, "Hello");
}

TEST(E2eRelayCryptoTest, ReceivePipelineDecryptsEncryptedEnvelope) {
  const std::filesystem::path data_dir = std::filesystem::temp_directory_path() / "pp_comms_e2e_pipeline_crypto";
  std::filesystem::remove_all(data_dir);
  InMemoryConversationStore store;
  InMemoryPeerSessions psk_store(store);
  ASSERT_TRUE(static_cast<bool>(store.SetDek(TestDek())));
  ASSERT_TRUE(static_cast<bool>(psk_store.SetDek(TestDek())));
  const test::TestAccount local = test::TestAccount::Make();
  const std::string local_account_id = local.account_id;
  // The peer's device, as its kept card lists it (filed under the fixture's readable id).
  const test::TestAccount peer = test::TestAccount::Make();
  const AccountCard peer_card = peer.DeviceCard();

  DirectChatTarget target;
  target.peer_identity_kind = "account";
  target.peer_identity_value = "account:peer";
  target.channel = ThreadChannel::E2e;
  auto thread = store.FindOrCreateDirectThread(target, "contact-peer", "Peer");
  ASSERT_TRUE(static_cast<bool>(thread));
  InstallTestPsk(psk_store, *thread);

  InMemoryGroupRosterStore roster_store(store);
  RelayReceivePipeline pipeline(
      store,
      [&peer_card](const std::string& account) -> std::optional<AccountCard> {
        return account == "account:peer" ? std::optional<AccountCard>(peer_card) : std::nullopt;
      },
      psk_store, test::ReceiveKeysOf(local), roster_store);

  RelayEnvelope envelope;
  envelope.envelope_version = kRelayEnvelopeVersion;
  envelope.message_id = "peer-msg-1";
  envelope.sender_contact_id = "account:peer";
  envelope.route.kind = "direct";
  envelope.route.channel = ThreadChannel::E2e;
  envelope.sender_seq = 1;
  envelope.session_epoch = 1;
  envelope.timestamp = 1;

  E2eEncryptParams params;
  params.text = "secret";
  params.channel = CryptoChannel::E2e;
  params.peer_contact_id = local_account_id;
  params.sender_contact_id = "account:peer";
  params.message_id = envelope.message_id;
  params.sender_seq = envelope.sender_seq;
  params.session_epoch = envelope.session_epoch;
  params.timestamp = envelope.timestamp;
  auto payload_b64 = E2eRelayPayloadCodec::EncryptText(params, TestMasterPsk());
  ASSERT_TRUE(static_cast<bool>(payload_b64));
  envelope.body.e2e.payload_b64 = *payload_b64;

  test::SignEnvelopeAs(peer, envelope);

  const RelayReceiveOutcome outcome = pipeline.ProcessEnvelope(envelope, local_account_id);
  EXPECT_EQ(outcome.decision, IngestDecision::AcceptBootstrap);
  EXPECT_TRUE(outcome.persisted);
}

// MESSAGE_ENCRYPTION § Frozen test vectors, "AEAD / codec": the published values are what this code seals (the steps
// EncryptChatPayloadBytes takes, with the vector's nonce for its random one) and what it opens on receive. `e2e` is
// channel 0 in the AAD (E023).
constexpr const char kVectorAPlaintext[] = "0100000000000000000548656c6c6f";
constexpr const char kVectorNonce[] = "000102030405060708090a0b0c0d0e0f1011121314151617";
constexpr const char kVectorAad[] =
    "0100000000000000000c72656c61793a626f62343536000000000000002436363065383430302d653239622d343164342d613731362d343436"
    "363535343430303031000000000000000e72656c61793a616c696365313233000000000000002a000000010000019063ddd3c8";
constexpr const char kVectorBlob[] =
    "01000102030405060708090a0b0c0d0e0f10111213141516175bcf49c9c23c055ef9d9c9895f6428b28a7df9e3b0c3b45341495e71eb7547";
constexpr const char kVectorPayload[] = "AQABAgMEBQYHCAkKCwwNDg8QERITFBUWF1vPScnCPAVe+dnJiV9kKLKKffnjsMO0U0FJXnHrdUc=";
/** The vector's payload as first published, sealed with `e2e` as channel 1 (before E023): no wire carries it. */
constexpr const char kPreE023Payload[] = "AQABAgMEBQYHCAkKCwwNDg8QERITFBUWF1vPScnCPAVe+dnJiV9kKBztMM3qj/Hi+RhfLy6wlhU=";

RelayEnvelope VectorEnvelope(const std::string& payload_b64) {
  RelayEnvelope envelope;
  envelope.envelope_version = kRelayEnvelopeVersion;
  envelope.message_id = "660e8400-e29b-41d4-a716-446655440001";
  envelope.sender_contact_id = "relay:alice123";
  envelope.route.kind = "direct";
  envelope.route.channel = ThreadChannel::E2e;
  envelope.sender_seq = 42;
  envelope.session_epoch = 1;
  envelope.timestamp = 1719662400456;
  envelope.body.e2e.payload_b64 = payload_b64;
  return envelope;
}

TEST(E2eRelayCryptoTest, TheContractVectorIsWhatThisCodeSealsAndOpens) {
  const RelayEnvelope envelope = VectorEnvelope(kVectorPayload);
  AadFields fields;
  fields.channel = CryptoChannel::E2e;
  fields.peer_contact_id = "relay:bob456";
  fields.sender_contact_id = envelope.sender_contact_id;
  fields.message_id = envelope.message_id;
  fields.sender_seq = envelope.sender_seq;
  fields.session_epoch = envelope.session_epoch;
  fields.timestamp = envelope.timestamp;
  const auto aad = CanonicalAad::Build(fields);
  ASSERT_TRUE(aad);
  EXPECT_EQ(BytesToHex(*aad), kVectorAad);

  const auto session_key = SessionKeyDeriver::Derive(TestMasterPsk(), CryptoChannel::E2e, 1);
  ASSERT_TRUE(session_key);
  EXPECT_EQ(BytesToHex(*session_key), "f7dab69eb0c862df230bc383c1dea363637a6caf2d46d7b57d1b45b5526a7358");
  const auto sealed = MessageCipher::Encrypt(*session_key, HexToBytes(kVectorAPlaintext).value(), *aad,
                                             HexToBytes(kVectorNonce).value());
  ASSERT_TRUE(sealed);
  const auto blob = EncryptedPayload::EncodeBlob(*sealed);
  ASSERT_TRUE(blob);
  EXPECT_EQ(BytesToHex(*blob), kVectorBlob);
  EXPECT_EQ(EncryptedPayload::EncodeBase64(*blob), kVectorPayload);

  // Received: the pair's session holds the vector's PSK; Bob opens what Alice sent.
  InMemoryConversationStore store;
  InMemoryPeerSessions psk_store(store);
  ASSERT_TRUE(store.SetDek(TestDek()) && psk_store.SetDek(TestDek()));
  DirectChatTarget target{
      .peer_identity_kind = "relay", .peer_identity_value = "relay:alice123", .channel = ThreadChannel::E2e};
  auto thread = store.FindOrCreateDirectThread(target, "contact-alice", "Alice");
  ASSERT_TRUE(thread);
  InstallTestPsk(psk_store, *thread);
  const PeerSessionKey key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(*thread));
  const auto opened = E2eRelayPayloadCodec::DecryptEnvelopePlaintext(envelope, "relay:bob456", key, psk_store);
  ASSERT_TRUE(opened) << opened.error().message;
  EXPECT_EQ(BytesToHex(*opened), kVectorAPlaintext);

  EXPECT_FALSE(
      E2eRelayPayloadCodec::DecryptEnvelopePlaintext(VectorEnvelope(kPreE023Payload), "relay:bob456", key, psk_store))
      << "sealed with e2e as channel 1: this code does not open it";
}

} // namespace
