#pragma once

// A newer app's message over a thread store (release-compatibility INVENTORY T1, T3; CR030): the receive pipeline
// keeps an unknown content type as received, shows it as "update to view", consumes its seq, and the row reads back
// the same after a restart. Each store a profile's chats are kept in runs these cases, the in-memory one in messaging's
// tests and the app's SQLite one in its storage tests (where the store once refused the row and the seq stalled).
// Include this in one test file of a binary and instantiate the suite with the store's kind:
//   INSTANTIATE_TEST_SUITE_P(Sqlite, TolerantReceiveConformance,
//                            ::testing::Values(ThreadStoreKind{"Sqlite", make}), ThreadStoreKindName);
#include "common/Serialize.hpp"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "core/crypto/CryptoUtil.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "messaging/RelayReceivePipeline.h"
#include "messaging/testing/TestAccount.h"

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/** Where one profile's chats are kept. */
class ThreadBackend {
public:
  virtual ~ThreadBackend() = default;
  virtual IThreadStore& Store() = 0;
  /** As after a restart: the store is opened again over what it kept (in memory: the same store). */
  virtual void Reopen() = 0;
};

struct ThreadStoreKind {
  std::string name;
  std::function<std::unique_ptr<ThreadBackend>()> make;
};

inline std::string ThreadStoreKindName(const ::testing::TestParamInfo<ThreadStoreKind>& info) {
  return info.param.name;
}
inline void PrintTo(const ThreadStoreKind& kind, std::ostream* os) {
  *os << kind.name;
}

class TolerantReceiveConformance : public ::testing::TestWithParam<ThreadStoreKind> {
protected:
  static constexpr const char* kPeer = "account:peer";

  static ByteVector TestMasterPsk() {
    return *HexToBytes("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
  }

  static std::vector<uint8_t> PayloadBytes(uint8_t version, uint8_t type, const std::string& text) {
    std::ostringstream oss;
    {
      OutputArchive ar(oss);
      ar & version;
      ar & type;
      WireLenUtf8 field{text};
      ar & field;
    }
    const std::string data = oss.str();
    return std::vector<uint8_t>(data.begin(), data.end());
  }

  void SetUp() override {
    backend_ = GetParam().make();
    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = kPeer;
    target.channel = ThreadChannel::E2e;
    auto thread = Store().FindOrCreateDirectThread(target, "contact-peer", "Peer");
    ASSERT_TRUE(thread);
    thread_id_ = thread->id;
    PeerSessionRecord record;
    record.key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(*thread));
    record.session_epoch = 1;
    record.master_psk_b64 = Base64Encode(TestMasterPsk());
    record.psk_verified_at = 1;
    ASSERT_TRUE(psk_store_.Save(record));
    MakePipeline();
  }

  void TearDown() override {
    pipeline_.reset();
    backend_.reset();
  }

  IThreadStore& Store() { return backend_->Store(); }

  /** A restart: the pipeline goes, the store is opened again and the rows come back from where they are kept. */
  void Restart() {
    pipeline_.reset();
    Store().Flush();
    backend_->Reopen();
    MakePipeline();
  }

  void MakePipeline() {
    pipeline_ = std::make_unique<RelayReceivePipeline>(
        Store(),
        [card = peer_.DeviceCard()](const std::string& account) -> std::optional<AccountCard> {
          return account == kPeer ? std::optional<AccountCard>(card) : std::nullopt;
        },
        psk_store_, ::pp::core::test::ReceiveKeysOf(local_), roster_store_);
  }

  RelayEnvelope Envelope(const uint64_t seq, const std::vector<uint8_t>& plaintext) {
    RelayEnvelope envelope;
    envelope.envelope_version = kRelayEnvelopeVersion;
    envelope.message_id = "peer-msg-" + std::to_string(seq);
    envelope.sender_contact_id = kPeer;
    envelope.route.kind = "direct";
    envelope.route.channel = ThreadChannel::E2e;
    envelope.sender_seq = seq;
    envelope.session_epoch = 1;
    envelope.timestamp = static_cast<int64_t>(1000 + seq);
    E2eEncryptParams params;
    params.channel = CryptoChannel::E2e;
    params.peer_contact_id = local_.account_id;
    params.sender_contact_id = kPeer;
    params.message_id = envelope.message_id;
    params.sender_seq = seq;
    params.session_epoch = 1;
    params.timestamp = envelope.timestamp;
    envelope.body.e2e.payload_b64 =
        E2eRelayPayloadCodec::EncryptChatPayloadBytes(params, plaintext, TestMasterPsk()).value();
    ::pp::core::test::SignEnvelopeAs(peer_, envelope);
    return envelope;
  }

  std::unique_ptr<ThreadBackend> backend_;
  InMemoryConversationStore side_; // the pair's session and the (unused) roster
  InMemoryPeerSessions psk_store_{side_};
  InMemoryGroupRosterStore roster_store_{side_};
  ::pp::core::test::TestAccount local_ = ::pp::core::test::TestAccount::Make();
  ::pp::core::test::TestAccount peer_ = ::pp::core::test::TestAccount::Make();
  std::unique_ptr<RelayReceivePipeline> pipeline_;
  std::string thread_id_;
};

TEST_P(TolerantReceiveConformance, AnUnknownContentTypeIsStoredAsReceivedAndItsSeqConsumed) {
  const std::vector<uint8_t> newer = PayloadBytes(1, 42, "a poll");
  const RelayReceiveOutcome outcome = pipeline_->ProcessEnvelope(Envelope(1, newer), local_.account_id);
  ASSERT_TRUE(outcome.persisted) << outcome.receive_failure_detail;
  ASSERT_TRUE(outcome.receive_failure);
  EXPECT_EQ(*outcome.receive_failure, ReceiveFailure::NeedsUpdate);
  EXPECT_EQ(Store().GetPeerSyncState(thread_id_, 1)->contiguous_peer_seq, 1u);

  const RelayReceiveOutcome next =
      pipeline_->ProcessEnvelope(Envelope(2, *ChatPayloadCodec::EncodeText("hello")), local_.account_id);
  EXPECT_EQ(next.decision, IngestDecision::AcceptContiguous) << "no stall behind it";

  Restart();
  auto rows = Store().GetMessages(thread_id_);
  ASSERT_TRUE(rows);
  ASSERT_EQ(rows->size(), 2u);
  const ThreadMessage& kept = rows->at(0).id == "peer-msg-1" ? rows->at(0) : rows->at(1);
  EXPECT_EQ(kept.content_type, ChatContentType::Unsupported);
  auto row = ChatPayloadCodec::EncodeToRow(kept);
  ASSERT_TRUE(row);
  EXPECT_EQ(*row, newer) << "the bytes as received, for the updated app to read";
  EXPECT_EQ(pipeline_->ProcessEnvelope(Envelope(1, newer), local_.account_id).decision, IngestDecision::BenignDuplicate)
      << "a redelivery is a duplicate, not a second row";
}

TEST_P(TolerantReceiveConformance, AHigherPayloadVersionIsKeptAfterARestartToo) {
  const RelayReceiveOutcome outcome =
      pipeline_->ProcessEnvelope(Envelope(1, PayloadBytes(2, 0, "v2")), local_.account_id);
  ASSERT_TRUE(outcome.persisted) << outcome.receive_failure_detail;
  EXPECT_EQ(outcome.receive_failure.value_or(ReceiveFailure::DecodeFailed), ReceiveFailure::NeedsUpdate);
  Restart();
  auto rows = Store().GetMessages(thread_id_);
  ASSERT_TRUE(rows);
  ASSERT_EQ(rows->size(), 1u);
  EXPECT_EQ(rows->front().content_type, ChatContentType::Unsupported);
}

} // namespace pp::messaging
