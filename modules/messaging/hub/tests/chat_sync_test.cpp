#include "delivery/testing/MockRelayClients.h"
#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"
#include "common/Utilities.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "delivery/EnvelopeSigner.h"
#include "core/people/PeerSigningKeyStore.h"
#include "delivery/types/RelayStreamKey.h"
#include "delivery/RelayWirePayload.h"
#include "conversation/EpochBumpCoordinator.h"
#include "conversation/PskSessionCoordinator.h"
#include "conversation/types/E2eIntegrityUtil.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "core/net/testing/MockOrgBackendClients.h"
#include "core/people/ContactsStore.h"
#include "core/crypto/MlDsa.h"
#include "core/people/IdentityStore.h"
#include "messaging/hub/ChatSyncWorkflow.h"
#include "core/people/DirectoryShadowCache.h"
#include "messaging/hub/InboxController.h"
#include "messaging/hub/PeerDisplaySources.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "messaging/ChatHistoryResponder.h"
#include "messaging/RelayReceivePipeline.h"
#include "messaging/testing/TestAccount.h"
#include "delivery/LocalKeysFromIdentity.h"
#include "delivery/PeerRequestAuth.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <functional>
#include <future>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <thread>
#include "messaging/types/Names.h"
#include "core/directory/DirectoryWords.h"

namespace {

using namespace pp::messaging;

ByteVector TestDek() {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(0xa0 + i);
  }
  return dek;
}

/**
 * The store in memory, with a hook run inside the seq-range query it is armed for (once): the point where history sync
 * reads the rows between its sync state's read and its write.
 */
class HookedStore : public InMemoryConversationStore {
public:
  Roe<std::vector<ThreadMessage>> GetMessagesBySeqRange(const std::string& thread_id,
                                                        const SeqRangeQuery& query) const override {
    auto rows = InMemoryConversationStore::GetMessagesBySeqRange(thread_id, query);
    if (hook && arm(query)) {
      std::function<void()> once = std::move(hook);
      hook = nullptr;
      once();
    }
    return rows;
  }

  /** Run once inside the next sync state read: the point where a sync has started and not yet asked anyone. */
  Roe<PeerSyncState> GetPeerSyncState(const std::string& thread_id, uint32_t session_epoch,
                                      const std::string& sender_device = {}) const override {
    if (sync_state_hook) {
      std::function<void()> once = std::move(sync_state_hook);
      sync_state_hook = nullptr;
      once();
    }
    return InMemoryConversationStore::GetPeerSyncState(thread_id, session_epoch, sender_device);
  }

  mutable std::function<bool(const SeqRangeQuery&)> arm;
  mutable std::function<void()> hook;
  mutable std::function<void()> sync_state_hook;
};

class SyncTestHarness {
public:
  explicit SyncTestHarness(const std::string& suffix, ThreadChannel chat = ThreadChannel::E2e)
      : data_dir(std::filesystem::temp_directory_path() / ("pp_comms_chat_sync_" + suffix)),
        channel(chat),
        store(),
        identity(data_dir.string(), "test"),
        psk_store(store),
        peer(test::TestAccount::Make()),
        roster_store(store),
        contacts(data_dir.string()),
        shadows(directory),
        labels(contacts, PeerDisplaySourcesFrom(shadows)),
        inbox(store, contacts, labels, &shadows),
        receive_pipeline(
            store,
            [this](const std::string& account) -> std::optional<AccountCard> {
              // The peer's device as its kept card lists it (filed under the fixture's readable id).
              return account == "account:peer" ? std::optional<AccountCard>(peer.DeviceCard()) : std::nullopt;
            },
            psk_store, LocalKeysFromIdentity(identity), roster_store),
        sync(store, identity, relay, receive_pipeline, inbox, peer_history_owner) {
    std::filesystem::remove_all(data_dir);
    if (!identity.SetDek(TestDek()) || !psk_store.SetDek(TestDek()) || !store.SetDek(TestDek())) {
      throw std::runtime_error("Failed to set test DEK");
    }

    Contact peer_contact;
    peer_contact.id = "contact-peer";
    peer_contact.remote.ids = {{pp::core::ContactIdKind::Account, "account:peer", true}};
    SyncContactMirrors(peer_contact);
    if (!contacts.Upsert(peer_contact)) {
      throw std::runtime_error("Failed to upsert peer contact");
    }

    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = "account:peer";
    target.channel = channel;

    auto created = store.FindOrCreateDirectThread(target, "contact-peer", "Peer");
    if (!created) {
      throw std::runtime_error("Failed to create thread");
    }
    thread = *created;

    if (!identity.LoadOrCreate()) {
      throw std::runtime_error("Failed to load identity");
    }
    {
      LocalIdentity updated = *identity.Get();
      updated.registered = true;
      if (!identity.Update(updated)) {
        throw std::runtime_error("Failed to set test relay id");
      }
    }
    local_account_id = identity.Get()->account_id;

    PeerSessionRecord psk;
    psk.key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(thread));
    psk.session_epoch = 1;
    const auto master = HexToBytes("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    if (!master) {
      throw std::runtime_error("Failed to build test PSK");
    }
    psk.master_psk_b64 = Base64Encode(*master);
    psk.psk_verified_at = 1;
    if (!psk_store.Save(psk)) {
      throw std::runtime_error("Failed to save test PSK");
    }
  }

  RelayEnvelope MakePeerEnvelope(uint64_t seq, const std::string& text, uint32_t epoch = 1) const {
    RelayEnvelope envelope;
    envelope.envelope_version = kRelayEnvelopeVersion;
    envelope.message_id = "peer-msg-" + std::to_string(seq);
    envelope.sender_contact_id = "account:peer";
    envelope.route.kind = "direct";
    envelope.route.channel = channel;

    const auto master = HexToBytes("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    if (!master) {
      throw std::runtime_error("Failed to build test PSK");
    }
    E2eEncryptParams params;
    params.text = text;
    params.channel = channel == ThreadChannel::E2e ? CryptoChannel::E2e : CryptoChannel::E2ePublic;
    params.peer_contact_id = local_account_id;
    params.sender_contact_id = "account:peer";
    params.message_id = envelope.message_id;
    params.sender_seq = seq;
    params.session_epoch = epoch;
    params.timestamp = static_cast<int64_t>(seq);
    auto payload = E2eRelayPayloadCodec::EncryptText(params, *master);
    if (!payload) {
      throw std::runtime_error("Failed to encode encrypted payload");
    }
    envelope.body.e2e.payload_b64 = *payload;
    envelope.sender_seq = seq;
    envelope.session_epoch = epoch;
    envelope.timestamp = static_cast<int64_t>(seq);
    envelope.stream_key =
        BuildCanonicalRelayStreamKey(local_account_id, "account:peer", channel, envelope.session_epoch);
    test::SignEnvelopeAs(peer, envelope);
    return envelope;
  }

  void SeedPeerSeq(uint64_t seq, const std::string& text) {
    ThreadMessage message;
    message.id = "local-seed-" + std::to_string(seq);
    message.thread_id = thread.id;
    message.sender_contact_id = "contact-peer";
    message.text = text;
    message.timestamp = static_cast<int64_t>(seq);
    message.delivery = MessageDelivery::Relayed;
    message.relay_visible = true;
    message.transport = MessageTransport::Relay;
    message.sender_seq = seq;
    message.session_epoch = 1;
    if (!store.AppendMessage(message)) {
      throw std::runtime_error("Failed to append seed message");
    }

    PeerSyncState state = DefaultPeerSyncState();
    state.contiguous_peer_seq = seq;
    state.loaded_min_seq = seq;
    state.loaded_max_seq = seq;
    if (!store.SetPeerSyncState(thread.id, 1, state)) {
      throw std::runtime_error("Failed to set sync state");
    }
  }

  std::filesystem::path data_dir;
  ThreadChannel channel;
  HookedStore store;
  IdentityStore identity;
  InMemoryPeerSessions psk_store;
  std::shared_ptr<MockRelayClient> relay = std::make_shared<MockRelayClient>();
  std::shared_ptr<MockChatHistoryPeerClient> peer_history_owner =
      std::make_shared<MockChatHistoryPeerClient>(); // the sync keeps it weakly
  MockChatHistoryPeerClient& peer_history = *peer_history_owner;
  /** The peer: its device signs what it sends. */
  test::TestAccount peer;
  InMemoryGroupRosterStore roster_store;
  ContactsStore contacts;
  MockDirectoryClient directory;
  DirectoryShadowCache shadows;
  PeerDisplayResolver labels;
  InboxController inbox;
  RelayReceivePipeline receive_pipeline;
  ChatSyncWorkflow sync;
  Thread thread;
  std::string local_account_id;
};

} // namespace

TEST(ChatSyncTest, MockFetchReturnsInjectedEnvelope) {
  SyncTestHarness harness("mock_fetch");
  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(2, "two"));

  ChatHistoryRequest request;
  request.requester_identity_kind = "account";
  request.requester_identity_value = harness.local_account_id;
  request.peer_identity_kind = "account";
  request.peer_identity_value = "account:peer";
  request.channel = ThreadChannel::E2e;
  request.session_epoch = 1;
  request.min_sender_seq = 2;
  request.max_sender_seq = 2;
  request.limit = 10;
  request.order = "asc";

  auto response = harness.relay->FetchChatHistory(request);
  ASSERT_TRUE(static_cast<bool>(response));
  ASSERT_EQ(response->messages.size(), 1u);
}

TEST(ChatSyncTest, ReceivePipelineIngestsGapFill) {
  SyncTestHarness harness("pipeline");
  harness.SeedPeerSeq(1, "one");

  const RelayReceiveOutcome outcome =
      harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(2, "two"), harness.local_account_id);
  EXPECT_EQ(outcome.decision, IngestDecision::AcceptContiguous);
  EXPECT_TRUE(outcome.persisted);
}

TEST(ChatSyncTest, RepairGapIngestsMissingPeerMessage) {
  SyncTestHarness harness("gap_repair");
  harness.SeedPeerSeq(1, "one");

  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(2, "two"));

  auto result = harness.sync.RepairGap(harness.thread.id, 2, 2);
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_EQ(result->ingested, 1u);
  EXPECT_FALSE(result->empty_gap_closed);

  auto messages = harness.store.GetMessages(harness.thread.id);
  ASSERT_TRUE(static_cast<bool>(messages));
  ASSERT_EQ(messages->size(), 2u);
  EXPECT_EQ(messages->back().text, "two");
  EXPECT_EQ(*messages->back().sender_seq, 2u);

  auto sync_state = harness.store.GetPeerSyncState(harness.thread.id, 1);
  ASSERT_TRUE(static_cast<bool>(sync_state));
  EXPECT_EQ(sync_state->contiguous_peer_seq, 2u);
}

TEST(ChatSyncTest, HistoryIsAskedOfTheRelaySetLaterTheOldOneLetGo) {
  // My relays moved stream history to another relay: the same workflow asks it from then on.
  SyncTestHarness harness("history_relay_moves");
  harness.SeedPeerSeq(1, "one");
  auto moved = std::make_shared<MockRelayClient>();
  moved->AddDeliveredEnvelope(harness.MakePeerEnvelope(2, "two"));
  std::weak_ptr<MockRelayClient> before = harness.relay;
  harness.sync.SetHistoryRelay(moved);
  harness.relay.reset();
  EXPECT_TRUE(before.expired()) << "the workflow no longer holds the relay it was given first";

  auto result = harness.sync.RepairGap(harness.thread.id, 2, 2);
  ASSERT_TRUE(static_cast<bool>(result)) << result.error().message;
  EXPECT_EQ(result->ingested, 1u) << "the gap is filled from the relay set later";
}

TEST(ChatSyncTest, EmptyGapCloseWhenAuthoritativeGuardPasses) {
  SyncTestHarness harness("empty_gap");
  harness.SeedPeerSeq(1, "one");

  auto result = harness.sync.RepairGap(harness.thread.id, 2, 2);
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_EQ(result->ingested, 0u);
  EXPECT_TRUE(result->empty_gap_closed);

  auto sync_state = harness.store.GetPeerSyncState(harness.thread.id, 1);
  ASSERT_TRUE(static_cast<bool>(sync_state));
  EXPECT_EQ(sync_state->contiguous_peer_seq, 2u);
  ASSERT_EQ(sync_state->empty_closed_seqs.size(), 1u);
  EXPECT_EQ(sync_state->empty_closed_seqs.front(), 2u);
}

TEST(ChatSyncTest, EmptyGapCloseBlockedWhenHigherSeqHeld) {
  SyncTestHarness harness("empty_gap_guard_fail");
  harness.SeedPeerSeq(1, "one");

  ThreadMessage higher;
  higher.id = "local-three";
  higher.thread_id = harness.thread.id;
  higher.sender_contact_id = "contact-peer";
  higher.text = "three";
  higher.timestamp = 3;
  higher.delivery = MessageDelivery::Relayed;
  higher.relay_visible = true;
  higher.transport = MessageTransport::Relay;
  higher.sender_seq = 3;
  higher.session_epoch = 1;
  ASSERT_TRUE(static_cast<bool>(harness.store.AppendMessage(higher)));

  auto result = harness.sync.RepairGap(harness.thread.id, 2, 2);
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_EQ(result->ingested, 0u);
  EXPECT_FALSE(result->empty_gap_closed);

  auto sync_state = harness.store.GetPeerSyncState(harness.thread.id, 1);
  ASSERT_TRUE(static_cast<bool>(sync_state));
  EXPECT_EQ(sync_state->contiguous_peer_seq, 1u);
  EXPECT_TRUE(sync_state->empty_closed_seqs.empty());
}

TEST(ChatSyncTest, LateFillAcceptsAfterAuthoritativeEmptyClose) {
  SyncTestHarness harness("late_fill");
  harness.SeedPeerSeq(1, "one");

  auto empty_close = harness.sync.RepairGap(harness.thread.id, 2, 2);
  ASSERT_TRUE(static_cast<bool>(empty_close));
  EXPECT_TRUE(empty_close->empty_gap_closed);

  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(2, "two"));
  const RelayReceiveOutcome outcome =
      harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(2, "two"), harness.local_account_id);
  EXPECT_EQ(outcome.decision, IngestDecision::AcceptLateFill);
  EXPECT_TRUE(outcome.persisted);

  auto sync_state = harness.store.GetPeerSyncState(harness.thread.id, 1);
  ASSERT_TRUE(static_cast<bool>(sync_state));
  EXPECT_EQ(sync_state->contiguous_peer_seq, 2u);
  EXPECT_TRUE(sync_state->empty_closed_seqs.empty());
}

TEST(ChatSyncTest, UserInitiatedSyncFetchesOlderHistory) {
  SyncTestHarness harness("user_older");
  harness.SeedPeerSeq(5, "five");

  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(3, "three"));

  auto result = harness.sync.UserInitiatedSync(harness.thread.id);
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_GE(result->ingested, 1u);

  auto messages = harness.store.GetMessages(harness.thread.id);
  ASSERT_TRUE(static_cast<bool>(messages));
  bool found_three = false;
  for (const ThreadMessage& message : *messages) {
    if (message.text == "three") {
      found_three = true;
      break;
    }
  }
  EXPECT_TRUE(found_three);
}

// An older message fetched goes before the later ones held: whoever kept a place among them is told.
TEST(ChatSyncTest, AMessageFetchedIntoItsPlaceSaysTheOrderMoved) {
  SyncTestHarness harness("order_moved");
  std::vector<std::string> moved;
  harness.inbox.SetOnChatOrderMoved([&moved](const std::string& thread_id) { moved.push_back(thread_id); });
  harness.SeedPeerSeq(5, "five");
  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(3, "three"));
  ASSERT_TRUE(harness.sync.UserInitiatedSync(harness.thread.id));
  EXPECT_EQ(moved, std::vector<std::string>{harness.thread.id});
  const auto rows = harness.store.GetMessages(harness.thread.id).value();
  ASSERT_EQ(rows.size(), 2u);
  EXPECT_EQ(rows[0].text, "three");
  EXPECT_EQ(rows[1].text, "five");

  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(6, "six"));
  ASSERT_TRUE(harness.sync.RepairGap(harness.thread.id, 6, 6));
  ASSERT_EQ(harness.store.GetMessages(harness.thread.id)->size(), 3u);
  EXPECT_EQ(moved.size(), 1u) << "the newest moves none";
}

TEST(ChatSyncTest, PeerDirectPreferredOverRelay) {
  SyncTestHarness harness("peer_first");
  harness.SeedPeerSeq(1, "one");

  harness.peer_history.SetPeerReachable("account:peer");
  harness.peer_history.AddDeliveredEnvelope(harness.MakePeerEnvelope(2, "via-direct"));

  auto result = harness.sync.RepairGap(harness.thread.id, 2, 2);
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_EQ(result->ingested, 1u);

  auto messages = harness.store.GetMessages(harness.thread.id);
  ASSERT_TRUE(static_cast<bool>(messages));
  ASSERT_EQ(messages->size(), 2u);
  EXPECT_EQ(messages->back().text, "via-direct");
  EXPECT_EQ(*messages->back().transport, MessageTransport::Direct);
}

TEST(ChatSyncTest, RetryGapSyncRepairsKnownGap) {
  SyncTestHarness harness("retry_gap");
  harness.SeedPeerSeq(1, "one");

  const RelayReceiveOutcome gap_outcome =
      harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(3, "three"), harness.local_account_id);
  EXPECT_EQ(gap_outcome.decision, IngestDecision::AcceptGap);

  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(2, "two"));

  auto result = harness.sync.RetryGapSync(harness.thread.id);
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_EQ(result->ingested, 1u);

  auto sync_state = harness.store.GetPeerSyncState(harness.thread.id, 1);
  ASSERT_TRUE(static_cast<bool>(sync_state));
  EXPECT_EQ(sync_state->contiguous_peer_seq, 3u);
  EXPECT_EQ(sync_state->phase, PeerSyncPhase::Ok);
}

TEST(ChatSyncTest, ScrollBackfillFetchesOlderHistory) {
  SyncTestHarness harness("scroll_backfill");
  harness.SeedPeerSeq(10, "ten");

  PeerSyncState state = DefaultPeerSyncState();
  state.contiguous_peer_seq = 10;
  state.loaded_min_seq = 10;
  state.loaded_max_seq = 10;
  state.history_floor_seq = 4;
  ASSERT_TRUE(static_cast<bool>(harness.store.SetPeerSyncState(harness.thread.id, 1, state)));

  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(7, "seven"));

  auto result = harness.sync.ScrollBackfill(harness.thread.id);
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_GE(result->ingested, 1u);

  auto messages = harness.store.GetMessages(harness.thread.id);
  ASSERT_TRUE(static_cast<bool>(messages));
  bool found_seven = false;
  for (const ThreadMessage& message : *messages) {
    if (message.text == "seven") {
      found_seven = true;
      break;
    }
  }
  EXPECT_TRUE(found_seven);
}

TEST(ChatSyncTest, GapRepairClampsWideSeqSpan) {
  SyncTestHarness harness("gap_clamp");
  harness.SeedPeerSeq(1, "one");

  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(2, "near"));
  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(502, "far"));

  auto result = harness.sync.RepairGap(harness.thread.id, 2, 600);
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_GE(result->ingested, 1u);

  auto messages = harness.store.GetMessages(harness.thread.id);
  ASSERT_TRUE(static_cast<bool>(messages));
  bool found_near = false;
  bool found_far = false;
  for (const ThreadMessage& message : *messages) {
    if (message.text == "near") {
      found_near = true;
    }
    if (message.text == "far") {
      found_far = true;
    }
  }
  EXPECT_TRUE(found_near);
  EXPECT_FALSE(found_far);
}

TEST(ChatSyncTest, CompromisedThreadBlocksSync) {
  SyncTestHarness harness("compromised_sync");
  harness.SeedPeerSeq(1, "one");

  PeerSyncState compromised = DefaultPeerSyncState();
  compromised.contiguous_peer_seq = 1;
  compromised.loaded_min_seq = 1;
  compromised.loaded_max_seq = 1;
  compromised.phase = PeerSyncPhase::Compromised;
  ASSERT_TRUE(static_cast<bool>(harness.store.SetPeerSyncState(harness.thread.id, 1, compromised)));

  auto tail = harness.sync.TailSync(harness.thread.id);
  ASSERT_FALSE(static_cast<bool>(tail));
  EXPECT_NE(tail.error().message.find("compromised"), std::string::npos);
}

TEST(ChatSyncTest, RelayFetch403ForNonPartyReturnsError) {
  SyncTestHarness harness("relay_403");
  harness.relay->SetFetchHistoryError("Relay history fetch failed with status 403");

  ChatHistoryRequest request;
  request.requester_identity_kind = "account";
  request.requester_identity_value = harness.local_account_id;
  request.peer_identity_kind = "account";
  request.peer_identity_value = "account:peer";
  request.channel = ThreadChannel::E2e;
  request.session_epoch = 1;
  request.min_sender_seq = 2;
  request.max_sender_seq = 2;
  request.limit = 10;
  request.order = "asc";

  auto response = harness.relay->FetchChatHistory(request);
  ASSERT_FALSE(static_cast<bool>(response));
  EXPECT_NE(response.error().message.find("403"), std::string::npos);
}

namespace {

/** The timeline's turn, as a mutex to try (taken and released at once: only its address); never inside the turn. */
std::mutex* TurnOf(SyncTestHarness& harness) {
  return harness.receive_pipeline.Timeline().Turn().mutex();
}

/**
 * The peer's `seq` taken on another worker at the hook's point, if the timeline's turn is free there (history sync
 * not in it): true when it was taken then. The turn's mutex is tried, never waited on: no timing.
 */
bool TakeElsewhereIfTurnFree(SyncTestHarness& harness, std::mutex* turn, const uint64_t seq) {
  const RelayEnvelope envelope = harness.MakePeerEnvelope(seq, "taken elsewhere");
  bool taken = false;
  std::thread worker([&]() {
    if (!turn->try_lock()) {
      return; // history sync is in the turn: the copy would wait for it
    }
    turn->unlock();
    taken = harness.receive_pipeline.ProcessEnvelope(envelope, harness.local_account_id).persisted;
  });
  worker.join();
  return taken;
}

} // namespace

// History sync's own sync-state writes (an empty gap closed, the tail moved through stored rows) take the timeline's
// turn: a copy committed on another worker meanwhile is neither overwritten nor overwrites them. The copy is taken
// in the middle of history sync's read-modify-write when that is outside the turn (before the fix), else after it.
TEST(ChatSyncTest, ACopyTakenWhileAnEmptyGapClosesIsKept) {
  SyncTestHarness harness("empty_gap_race");
  harness.SeedPeerSeq(1, "one");
  bool taken_inside = false;
  harness.store.arm = [](const SeqRangeQuery& query) {
    return query.min_sender_seq == std::optional<uint64_t>(3) && !query.max_sender_seq; // the empty-gap guard
  };
  harness.store.hook = [&, turn = TurnOf(harness)]() { taken_inside = TakeElsewhereIfTurnFree(harness, turn, 3); };

  auto result = harness.sync.RepairGap(harness.thread.id, 2, 2); // the relay has nothing at 2
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_FALSE(harness.store.hook) << "the hook ran";
  if (!taken_inside) {
    ASSERT_TRUE(harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(3, "three"), harness.local_account_id)
                    .persisted);
  }
  const PeerSyncState state = harness.store.GetPeerSyncState(harness.thread.id, 1).value();
  EXPECT_EQ(state.loaded_max_seq, 3u) << "the copy at 3 is not dropped from the state (taken inside: " << taken_inside
                                      << ")";
  EXPECT_EQ(state.contiguous_peer_seq, 3u);
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
}

TEST(ChatSyncTest, ACopyTakenWhileTheTailMovesThroughStoredRowsIsKept) {
  SyncTestHarness harness("advance_race");
  harness.SeedPeerSeq(1, "one");
  // 3 is here, 2 is not: the chat waits in Gap.
  ThreadMessage three;
  three.id = "local-three";
  three.thread_id = harness.thread.id;
  three.sender_contact_id = "contact-peer";
  three.text = "three";
  three.timestamp = 3;
  three.delivery = MessageDelivery::Relayed;
  three.relay_visible = true;
  three.transport = MessageTransport::Relay;
  three.sender_seq = 3;
  three.session_epoch = 1;
  ASSERT_TRUE(static_cast<bool>(harness.store.AppendMessage(three)));
  PeerSyncState gap = harness.store.GetPeerSyncState(harness.thread.id, 1).value();
  gap.loaded_max_seq = 3;
  gap.phase = PeerSyncPhase::Gap;
  ASSERT_TRUE(static_cast<bool>(harness.store.SetPeerSyncState(harness.thread.id, 1, gap)));
  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(2, "two"));

  bool taken_inside = false;
  harness.store.arm = [](const SeqRangeQuery& query) {
    return query.min_sender_seq == std::optional<uint64_t>(3) && query.max_sender_seq == std::optional<uint64_t>(3);
  };
  harness.store.hook = [&, turn = TurnOf(harness)]() { taken_inside = TakeElsewhereIfTurnFree(harness, turn, 4); };

  auto result = harness.sync.RepairGap(harness.thread.id, 2, 2);
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_EQ(result->ingested, 1u);
  EXPECT_FALSE(harness.store.hook) << "the hook ran";
  if (!taken_inside) {
    ASSERT_TRUE(harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(4, "four"), harness.local_account_id)
                    .persisted);
  }
  const PeerSyncState state = harness.store.GetPeerSyncState(harness.thread.id, 1).value();
  EXPECT_EQ(state.loaded_max_seq, 4u) << "the copy at 4 is not dropped from the state (taken inside: " << taken_inside
                                      << ")";
  EXPECT_EQ(state.contiguous_peer_seq, 4u);
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
}

/** A peer history client whose transport was stopped after the reach check: every ask is answered "detached". */
class DetachedHistoryClient final : public IChatHistoryPeerClient {
public:
  bool IsPeerReachable(const std::string&) const override { return true; }
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest&) override {
    ++asks;
    return Error("amp chat-history: detached");
  }
  std::atomic<int> asks{0};
};

// A sync holds the peer history client it started with to its end. The transports detaching meanwhile (the mesh went)
// leave it a client that answers at once without the mesh (the binding's tests cover that answer): the sync asks the
// relay instead.
TEST(ChatSyncTest, ASyncHoldingThePeerClientAcrossADetachAsksTheRelay) {
  SyncTestHarness harness("detach_mid_sync");
  harness.SeedPeerSeq(1, "one");
  harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(2, "via-relay"));

  const auto client = std::make_shared<DetachedHistoryClient>();
  harness.sync.SetPeerHistoryClient(client);

  ChatHistoryRequest request;
  request.requester_identity_kind = "account";
  request.requester_identity_value = harness.local_account_id;
  request.peer_identity_kind = "account";
  request.peer_identity_value = "account:peer";
  request.channel = ThreadChannel::E2e;
  request.session_epoch = 1;
  request.min_sender_seq = 2;
  request.max_sender_seq = 2;
  request.limit = 10;
  request.order = "asc";
  auto promise = std::make_shared<std::promise<Roe<ChatSyncResult>>>();
  auto future = promise->get_future();
  harness.sync.FetchChatTargetMessagesAsync(harness.thread.id, request, [promise](Roe<ChatSyncResult> value) {
    try {
      promise->set_value(std::move(value));
    } catch (const std::future_error&) {
    }
  });
  ASSERT_EQ(future.wait_for(std::chrono::seconds(30)), std::future_status::ready);
  auto result = future.get();
  EXPECT_EQ(client->asks.load(), 1) << "the peer was asked first";
  ASSERT_TRUE(result) << result.error().message;
  EXPECT_EQ(result->ingested, 1u);
  auto messages = harness.store.GetMessages(harness.thread.id);
  ASSERT_TRUE(messages);
  ASSERT_EQ(messages->size(), 2u);
  EXPECT_EQ(messages->back().text, "via-relay");
  EXPECT_EQ(*messages->back().transport, MessageTransport::Relay);
}

namespace {

/** A peer that answers at most `most` messages at a time and says that there are more. */
class ShortPages : public MockChatHistoryPeerClient {
public:
  explicit ShortPages(size_t most) : most_(most) {}
  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest& request) override {
    auto page = MockChatHistoryPeerClient::FetchChatHistory(request);
    if (page && page->messages.size() > most_) {
      page->messages.resize(most_);
      page->has_more = true;
    }
    return page;
  }

private:
  size_t most_;
};

} // namespace

TEST(ChatSyncTest, OlderHistoryComesPageByPage) {
  SyncTestHarness harness("older_pages");
  const auto pages = std::make_shared<ShortPages>(5);
  pages->SetPeerReachable("account:peer");
  for (uint64_t seq = 1; seq <= 12; ++seq) {
    pages->AddDeliveredEnvelope(harness.MakePeerEnvelope(seq, "text " + std::to_string(seq)));
  }
  harness.sync.SetPeerHistoryClient(pages);
  harness.SeedPeerSeq(13, "last");

  for (const uint64_t from : {8u, 3u, 1u}) {
    ASSERT_TRUE(harness.sync.ScrollBackfill(harness.thread.id));
    EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 1)->loaded_min_seq, from);
  }
  EXPECT_EQ(harness.store.GetMessages(harness.thread.id)->size(), 13u);
}

TEST(ChatSyncTest, EachNextMessageRepairsOnFromWhereTheLastPageEnded) {
  SyncTestHarness harness("next_message_pages");
  const auto pages = std::make_shared<ShortPages>(5);
  pages->SetPeerReachable("account:peer");
  for (uint64_t seq = 2; seq <= 16; ++seq) {
    pages->AddDeliveredEnvelope(harness.MakePeerEnvelope(seq, "text " + std::to_string(seq)));
  }
  harness.sync.SetPeerHistoryClient(pages);
  harness.SeedPeerSeq(1, "one");

  // As the hub asks when a message arrives past the contiguous run: from the run's end to just before the message.
  for (const uint64_t seq : {14u, 15u, 16u}) {
    ASSERT_TRUE(
        harness.receive_pipeline
            .ProcessEnvelope(harness.MakePeerEnvelope(seq, "text " + std::to_string(seq)), harness.local_account_id)
            .persisted);
    const uint64_t run = harness.store.GetPeerSyncState(harness.thread.id, 1)->contiguous_peer_seq;
    ASSERT_TRUE(harness.sync.RepairGap(harness.thread.id, run + 1, seq - 1));
  }
  const PeerSyncState state = harness.store.GetPeerSyncState(harness.thread.id, 1).value();
  EXPECT_EQ(state.contiguous_peer_seq, 16u);
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
  EXPECT_EQ(harness.store.GetMessages(harness.thread.id)->size(), 16u);
}

namespace {

/**
 * The peer's device answering from its own store, as a device does (ChatHistoryResponder), `page_bytes` a page; its
 * messages are of `epoch`.
 */
class AnsweringPeer : public IChatHistoryPeerClient {
public:
  AnsweringPeer(const SyncTestHarness& harness, uint64_t sent, size_t page_bytes, uint32_t epoch = 1)
      : harness_(harness), page_bytes_(page_bytes), sessions_(store_), resolver_(keys_) {
    EXPECT_TRUE(sessions_.SetDek(TestDek()) && store_.SetDek(TestDek()));
    PeerSigningKeyRecord key;
    key.signing_public_key_b64 =
        test::TypedSigningB64(*Base64Decode(harness.identity.Get()->account_signing_public_key_b64));
    key.source = "test";
    keys_.Put("account", harness.local_account_id, key);

    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = harness.local_account_id;
    target.channel = harness.channel;
    const Thread thread = store_.FindOrCreateDirectThread(target, "contact-us", "Us").value();
    PeerSessionRecord session =
        harness.psk_store.Load(E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(harness.thread)))
            .value()
            .value();
    session.key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(thread));
    session.session_epoch = epoch;
    EXPECT_TRUE(sessions_.Save(session));
    for (uint64_t seq = 1; seq <= sent; ++seq) {
      ThreadMessage message;
      message.id = "peer-msg-" + std::to_string(seq);
      message.thread_id = thread.id;
      message.sender_contact_id = kLocalSelfContactId;
      message.text = "text " + std::to_string(seq);
      message.timestamp = static_cast<int64_t>(seq);
      message.sender_seq = seq;
      message.session_epoch = epoch;
      EXPECT_TRUE(store_.AppendMessage(message));
    }
  }

  bool IsPeerReachable(const std::string& peer) const override { return peer == "account:peer"; }

  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest& request) override {
    ChatHistoryRequest asked = request;
    const std::string link = harness_.peer.device.peer_id + "-asker";
    if (auto ok = PeerRequestAuth::Sign(
            asked, harness_.local_account_id, link, util::NowUnixMs(),
            [this](const std::vector<uint8_t>& bytes) { return harness_.identity.SignBytes(bytes); });
        !ok) {
      return ok.error();
    }
    return ChatHistoryResponder::Serve(
        store_, sessions_, asked, "account:peer", harness_.peer.device.peer_id,
        [this](const std::vector<uint8_t>& bytes) { return harness_.peer.device.Sign(bytes); }, /*own_card_at=*/0, link,
        resolver_, util::NowUnixMs(), page_bytes_);
  }

  /** The peer's message `seq` reaches the chat of `harness` by itself. */
  bool SendTo(SyncTestHarness& harness, const uint64_t seq) {
    ChatHistoryRequest ask;
    ask.peer_identity_kind = "account";
    ask.peer_identity_value = "account:peer";
    ask.requester_identity_value = harness.local_account_id;
    ask.requester_account_id = harness.local_account_id;
    ask.channel = harness.channel;
    ask.session_epoch = 1;
    ask.min_sender_seq = seq;
    ask.max_sender_seq = seq;
    const auto answer = FetchChatHistory(ask);
    EXPECT_TRUE(answer) << (answer ? "" : answer.error().message);
    return answer && answer->messages.size() == 1 &&
           harness.receive_pipeline.ProcessEnvelope(answer->messages.front(), harness.local_account_id).persisted;
  }

private:
  const SyncTestHarness& harness_;
  size_t page_bytes_;
  InMemoryConversationStore store_;
  InMemoryPeerSessions sessions_;
  PeerSigningKeyStore keys_;
  PeerSigningKeyResolver resolver_;
};

constexpr size_t kWholePage = 256 * 1024;
constexpr size_t kSmallPage = 48 * 1024; // a few messages

/** The peer's numbers held, lowest first. */
std::vector<uint64_t> HeldSeqs(const SyncTestHarness& harness) {
  std::vector<uint64_t> seqs;
  const std::vector<ThreadMessage> rows = harness.store.GetMessages(harness.thread.id).value();
  for (const ThreadMessage& row : rows) {
    seqs.push_back(row.sender_seq.value_or(0));
  }
  std::ranges::sort(seqs);
  return seqs;
}

std::vector<uint64_t> SeqsFromTo(uint64_t from, uint64_t to) {
  std::vector<uint64_t> seqs(to - from + 1);
  std::iota(seqs.begin(), seqs.end(), from);
  return seqs;
}

} // namespace

// Opening the chat takes what the peer sent since, in order, page after page.
TEST(ChatSyncTest, OpeningTheChatTakesWhatFollowsInOrder) {
  for (const size_t page_bytes : {kWholePage, kSmallPage}) {
    for (const uint64_t missed : {1u, 33u, 60u}) {
      SCOPED_TRACE(std::to_string(missed) + " missed, a page of " + std::to_string(page_bytes));
      SyncTestHarness harness("open_follows");
      const auto peer = std::make_shared<AnsweringPeer>(harness, 1 + missed, page_bytes);
      harness.sync.SetPeerHistoryClient(peer);
      harness.SeedPeerSeq(1, "one");

      const auto taken = harness.sync.TailSync(harness.thread.id);
      ASSERT_TRUE(taken) << taken.error().message;
      EXPECT_EQ(taken->ingested, missed);
      EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(1, 1 + missed));
      const PeerSyncState state = harness.store.GetPeerSyncState(harness.thread.id, 1).value();
      EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
      EXPECT_EQ(state.contiguous_peer_seq, 1 + missed);
    }
  }
}

// A private chat cleared here, and then both sides take a new code at the epoch they are in. The peer still holds what
// it sent before: a sync that asks it for what follows, or for a gap, brings nothing of what was cleared.
TEST(ChatSyncTest, WhatWasClearedStaysAwayUnderANewCodeAtTheSameEpoch) {
  for (const bool deleted : {false, true}) {
    for (const bool gap : {false, true}) {
      SCOPED_TRACE(std::string(deleted ? "deleted" : "cleared") + (gap ? ", over a gap" : ""));
      SyncTestHarness harness("new_code_same_epoch");
      for (uint64_t seq = 1; seq <= 4; ++seq) {
        harness.SeedPeerSeq(seq, "text " + std::to_string(seq));
      }
      if (deleted) {
        const DirectChatTarget target = DirectChatTargetOf(harness.thread);
        ASSERT_TRUE(harness.store.DeleteThread(harness.thread.id));
        harness.thread = harness.store.FindOrCreateDirectThread(target, "contact-peer", "Peer").value();
      } else {
        ASSERT_TRUE(harness.store.ClearMessages(harness.thread.id, ClearMessagesOptions{}));
      }
      harness.store.ForgetRemovedIds();
      const std::string code = Base64Encode(ByteVector(kMasterPskSize, 0x5a));
      ASSERT_TRUE(PskSessionCoordinator(harness.store, harness.psk_store).ImportRawBase64(harness.thread.id, code));
      const auto peer = std::make_shared<AnsweringPeer>(harness, 7, kWholePage); // 1..4 of before, 5..7 since
      harness.sync.SetPeerHistoryClient(peer);
      if (gap) { // it has sent 5, and then 7
        ASSERT_TRUE(peer->SendTo(harness, 5));
        ASSERT_TRUE(peer->SendTo(harness, 7));
        ASSERT_EQ(HeldSeqs(harness), (std::vector<uint64_t>{5, 7}));
      }

      (void)(gap ? harness.sync.RetryGapSync(harness.thread.id) : harness.sync.TailSync(harness.thread.id));
      EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(5, 7));
      (void)harness.sync.ScrollBackfill(harness.thread.id);
      (void)harness.sync.TailSync(harness.thread.id);
      EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(5, 7)) << "also scrolled back";
      EXPECT_FALSE(IsE2eThreadCompromised(harness.store, harness.thread.id));
    }
  }
}

// A public chat cleared on this device: opening it takes the newest page of what came since, at each opening.
TEST(ChatSyncTest, OpeningAClearedPublicChatTakesItsNewestPage) {
  constexpr uint64_t kCleared = 3;
  constexpr uint64_t kSent = 70;
  SyncTestHarness harness("open_cleared_public", ThreadChannel::E2ePublic);
  const auto peer = std::make_shared<AnsweringPeer>(harness, kSent, kWholePage);
  harness.sync.SetPeerHistoryClient(peer);
  PeerSyncState cleared = DefaultPeerSyncState();
  cleared.history_floor_seq = kCleared;
  ASSERT_TRUE(harness.store.SetPeerSyncState(harness.thread.id, 1, cleared));

  const auto taken = harness.sync.TailSync(harness.thread.id);
  ASSERT_TRUE(taken) << taken.error().message;
  EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(kSent + 1 - kDefaultTailSyncLimit, kSent));
}

// A device that holds nothing of the chat takes its newest page, and the older ones on a scroll up.
TEST(ChatSyncTest, WithNothingHeldTheNewestPageComesThenTheOlder) {
  constexpr uint64_t kSent = 60;
  for (const size_t page_bytes : {kWholePage, kSmallPage}) {
    SCOPED_TRACE("a page of " + std::to_string(page_bytes));
    SyncTestHarness harness("open_empty");
    const auto peer = std::make_shared<AnsweringPeer>(harness, kSent, page_bytes);
    harness.sync.SetPeerHistoryClient(peer);

    const auto newest = harness.sync.TailSync(harness.thread.id);
    ASSERT_TRUE(newest) << newest.error().message;
    ASSERT_GT(newest->ingested, 0u);
    uint64_t lowest = kSent + 1 - newest->ingested;
    EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(lowest, kSent));
    for (size_t asks = 0; lowest > 1 && asks < kSent; ++asks) {
      const auto older = harness.sync.ScrollBackfill(harness.thread.id);
      ASSERT_TRUE(older) << older.error().message;
      ASSERT_GT(older->ingested, 0u);
      lowest -= older->ingested;
      EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(lowest, kSent));
    }
    EXPECT_EQ(lowest, 1u);
    EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 1)->phase, PeerSyncPhase::Ok);
  }
}

namespace {

/** The peer's messages, sent in an order of the answerer's own; counts what it is asked. */
class AnswersInItsOrder : public MockChatHistoryPeerClient {
public:
  enum class Order { AsAsked, OldestFirst, NewestFirst, Mixed };

  AnswersInItsOrder(const SyncTestHarness& harness, uint64_t sent, Order order) : order_(order) {
    SetPeerReachable("account:peer");
    for (uint64_t seq = 1; seq <= sent; ++seq) {
      AddDeliveredEnvelope(harness.MakePeerEnvelope(seq, "text " + std::to_string(seq)));
    }
  }

  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest& request) override {
    ++asks;
    auto page = MockChatHistoryPeerClient::FetchChatHistory(request);
    if (!page || order_ == Order::AsAsked) {
      return page;
    }
    std::ranges::sort(page->messages, {}, &RelayEnvelope::sender_seq);
    if (order_ == Order::NewestFirst) {
      std::ranges::reverse(page->messages);
    } else if (order_ == Order::Mixed) {
      std::ranges::stable_partition(page->messages, [](const RelayEnvelope& e) { return e.sender_seq % 3 == 0; });
    }
    return page;
  }

  size_t asks = 0;

private:
  Order order_;
};

constexpr AnswersInItsOrder::Order kOrders[] = {AnswersInItsOrder::Order::AsAsked,
                                                AnswersInItsOrder::Order::OldestFirst,
                                                AnswersInItsOrder::Order::NewestFirst, AnswersInItsOrder::Order::Mixed};

/** An answerer that always says that there is more: with nothing (`page` empty), or with one page again and again. */
class AlwaysHasMore : public MockChatHistoryPeerClient {
public:
  explicit AlwaysHasMore(std::vector<RelayEnvelope> page) : page_(std::move(page)) { SetPeerReachable("account:peer"); }

  Roe<ChatHistoryResponse> FetchChatHistory(const ChatHistoryRequest& request) override {
    ++asks;
    ChatHistoryResponse response;
    response.channel = request.channel;
    response.session_epoch = request.session_epoch;
    response.messages = page_;
    response.has_more = true;
    return response;
  }

  size_t asks = 0;

private:
  std::vector<RelayEnvelope> page_;
};

} // namespace

// Opening the chat asks for what follows the last message held, oldest first, and takes each page in the order of its
// numbers whatever order it came in; one sync goes on to the end.
TEST(ChatSyncTest, WhatFollowsIsTakenInOrderWhoeverAnswers) {
  for (const auto order : kOrders) {
    for (const uint64_t missed : {33u, 51u, 120u}) {
      SCOPED_TRACE(std::to_string(missed) + " missed, order " + std::to_string(static_cast<int>(order)));
      SyncTestHarness harness("follows_any_order");
      const auto peer = std::make_shared<AnswersInItsOrder>(harness, 1 + missed, order);
      harness.sync.SetPeerHistoryClient(peer);
      harness.SeedPeerSeq(1, "one");

      const auto taken = harness.sync.TailSync(harness.thread.id);
      ASSERT_TRUE(taken) << taken.error().message;
      EXPECT_EQ(taken->ingested, missed);
      EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(1, 1 + missed));
      const PeerSyncState state = harness.store.GetPeerSyncState(harness.thread.id, 1).value();
      EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
      EXPECT_EQ(state.contiguous_peer_seq, 1 + missed);
      EXPECT_EQ(peer->asks, (missed + kDefaultTailSyncLimit - 1) / kDefaultTailSyncLimit);
    }
  }
}

// The same through the relay, which answers when the peer's device is not there.
TEST(ChatSyncTest, WhatFollowsIsTakenInOrderFromTheRelay) {
  constexpr uint64_t kMissed = 60;
  SyncTestHarness harness("follows_relay");
  harness.SeedPeerSeq(1, "one");
  for (uint64_t seq = 2; seq <= 1 + kMissed; ++seq) {
    harness.relay->AddDeliveredEnvelope(harness.MakePeerEnvelope(seq, "text"));
  }
  const auto taken = harness.sync.TailSync(harness.thread.id);
  ASSERT_TRUE(taken) << taken.error().message;
  EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(1, 1 + kMissed));
  EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 1)->phase, PeerSyncPhase::Ok);
}

// With nothing held: the newest page, and what follows the floor in a chat that was cleared.
TEST(ChatSyncTest, WithNothingHeldAPageIsTakenInOrderWhoeverAnswers) {
  for (const auto order : kOrders) {
    for (const uint64_t sent : {2u, 60u}) {
      SCOPED_TRACE(std::to_string(sent) + " sent, order " + std::to_string(static_cast<int>(order)));
      SyncTestHarness harness("nothing_any_order");
      const auto peer = std::make_shared<AnswersInItsOrder>(harness, sent, order);
      harness.sync.SetPeerHistoryClient(peer);
      ASSERT_TRUE(harness.sync.TailSync(harness.thread.id));
      EXPECT_EQ(HeldSeqs(harness),
                SeqsFromTo(sent > kDefaultTailSyncLimit ? sent - kDefaultTailSyncLimit + 1 : 1, sent));
      EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 1)->phase, PeerSyncPhase::Ok);
    }
    {
      constexpr uint64_t kFloor = 7;
      SCOPED_TRACE("cleared, order " + std::to_string(static_cast<int>(order)));
      SyncTestHarness harness("cleared_any_order");
      const auto peer = std::make_shared<AnswersInItsOrder>(harness, kFloor + 60, order);
      harness.sync.SetPeerHistoryClient(peer);
      PeerSyncState cleared = DefaultPeerSyncState();
      cleared.history_floor_seq = kFloor;
      ASSERT_TRUE(harness.store.SetPeerSyncState(harness.thread.id, 1, cleared));
      ASSERT_TRUE(harness.sync.TailSync(harness.thread.id));
      EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(kFloor + 1, kFloor + 60));
      EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 1)->phase, PeerSyncPhase::Ok);
    }
  }
}

// Scrolling up: each page joins on to the oldest message held, whatever order it came in.
TEST(ChatSyncTest, OlderHistoryIsTakenInOrderWhoeverAnswers) {
  for (const auto order : kOrders) {
    SCOPED_TRACE(static_cast<int>(order));
    SyncTestHarness harness("older_any_order");
    const auto peer = std::make_shared<AnswersInItsOrder>(harness, 59, order);
    harness.sync.SetPeerHistoryClient(peer);
    harness.SeedPeerSeq(60, "last");
    for (const uint64_t from : {35u, 10u, 1u}) {
      ASSERT_TRUE(harness.sync.ScrollBackfill(harness.thread.id));
      EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 1)->loaded_min_seq, from);
    }
    EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(1, 60));
    EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 1)->phase, PeerSyncPhase::Ok);
  }
}

// One sync asks for ten pages at most; the rest comes with the next ones.
TEST(ChatSyncTest, OneSyncAsksForTenPagesAtMost) {
  constexpr uint64_t kMissed = 120;
  SyncTestHarness harness("ten_pages");
  const auto pages = std::make_shared<ShortPages>(5);
  pages->SetPeerReachable("account:peer");
  for (uint64_t seq = 2; seq <= 1 + kMissed; ++seq) {
    pages->AddDeliveredEnvelope(harness.MakePeerEnvelope(seq, "text"));
  }
  harness.sync.SetPeerHistoryClient(pages);
  harness.SeedPeerSeq(1, "one");
  for (const uint64_t through : {51u, 101u, 121u}) {
    ASSERT_TRUE(harness.sync.TailSync(harness.thread.id));
    EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(1, through));
  }
}

// An answerer that always has more is asked on only while its pages move the run: an empty page is the sync's last, and
// so is the same page again. Nothing is closed as empty on its word.
TEST(ChatSyncTest, AnAnswererThatAlwaysHasMoreIsNotAskedOnWithoutProgress) {
  {
    SyncTestHarness harness("always_more_empty");
    const auto peer = std::make_shared<AlwaysHasMore>(std::vector<RelayEnvelope>{});
    harness.sync.SetPeerHistoryClient(peer);
    harness.SeedPeerSeq(1, "one");
    ASSERT_TRUE(harness.sync.TailSync(harness.thread.id));
    EXPECT_EQ(peer->asks, 1u);
    const auto repaired = harness.sync.RepairGap(harness.thread.id, 2, 4);
    ASSERT_TRUE(repaired);
    EXPECT_FALSE(repaired->empty_gap_closed);
    EXPECT_EQ(peer->asks, 2u);
    const PeerSyncState state = harness.store.GetPeerSyncState(harness.thread.id, 1).value();
    EXPECT_EQ(state.contiguous_peer_seq, 1u);
    EXPECT_TRUE(state.empty_closed_seqs.empty());
  }
  {
    SyncTestHarness harness("always_more_again");
    std::vector<RelayEnvelope> page;
    for (const uint64_t seq : {4u, 3u, 2u}) {
      page.push_back(harness.MakePeerEnvelope(seq, "text"));
    }
    const auto peer = std::make_shared<AlwaysHasMore>(std::move(page));
    harness.sync.SetPeerHistoryClient(peer);
    harness.SeedPeerSeq(1, "one");
    ASSERT_TRUE(harness.sync.TailSync(harness.thread.id));
    EXPECT_EQ(peer->asks, 2u) << "the page that moved the run, and the one that did not";
    EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(1, 4));
    EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 1)->phase, PeerSyncPhase::Ok);
  }
}

// A gap is repaired to its end by one ask of the person's, page after page, and lasts until nothing is missing.
TEST(ChatSyncTest, AGapIsRepairedToItsEnd) {
  SyncTestHarness harness("gap_pages");
  const auto pages = std::make_shared<ShortPages>(5);
  pages->SetPeerReachable("account:peer");
  harness.sync.SetPeerHistoryClient(pages);
  harness.SeedPeerSeq(1, "one");
  const auto take = [&harness](uint64_t seq) {
    return harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(seq, "text"), harness.local_account_id)
        .decision;
  };
  const auto phase = [&harness] { return harness.store.GetPeerSyncState(harness.thread.id, 1)->phase; };
  ASSERT_EQ(take(14), IngestDecision::AcceptGap);
  EXPECT_EQ(take(2), IngestDecision::AcceptContiguous);
  EXPECT_EQ(phase(), PeerSyncPhase::Gap) << "3 to 13 are still missing";

  for (uint64_t seq = 3; seq <= 13; ++seq) {
    pages->AddDeliveredEnvelope(harness.MakePeerEnvelope(seq, "text"));
  }
  ASSERT_TRUE(harness.sync.RetryGapSync(harness.thread.id));
  EXPECT_EQ(phase(), PeerSyncPhase::Ok);
  EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(1, 14));
}

// While messages before the newest one are missing, opening the chat asks from the first missing one: they come first.
TEST(ChatSyncTest, WithAGapOpeningTheChatTakesTheMissingOnesFirst) {
  constexpr uint64_t kSent = 80;
  SyncTestHarness harness("gap_then_open");
  harness.SeedPeerSeq(1, "one");
  ASSERT_EQ(
      harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(20, "text"), harness.local_account_id).decision,
      IngestDecision::AcceptGap);
  const auto peer = std::make_shared<AnswersInItsOrder>(harness, kSent, AnswersInItsOrder::Order::AsAsked);
  harness.sync.SetPeerHistoryClient(peer);
  ASSERT_TRUE(harness.sync.TailSync(harness.thread.id));
  EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(1, kSent));
  const PeerSyncState state = harness.store.GetPeerSyncState(harness.thread.id, 1).value();
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
  EXPECT_EQ(state.contiguous_peer_seq, kSent);
}

// A hole that nobody can fill: in a private chat the missing ones come first, and nothing past the newest message is
// asked for while one is missing.
TEST(ChatSyncTest, AHoleNobodyCanFillStaysAGapInAPrivateChat) {
  SyncTestHarness harness("hole_private");
  harness.SeedPeerSeq(1, "one");
  const auto peer = std::make_shared<ShortPages>(50);
  peer->SetPeerReachable("account:peer");
  for (uint64_t seq = 3; seq <= 80; ++seq) {
    peer->AddDeliveredEnvelope(harness.MakePeerEnvelope(seq, "text"));
  }
  ASSERT_TRUE(harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(20, "text"), harness.local_account_id)
                  .persisted);
  harness.sync.SetPeerHistoryClient(peer);
  std::vector<uint64_t> held = SeqsFromTo(3, 20);
  held.insert(held.begin(), 1);
  for (int opening = 0; opening < 2; ++opening) {
    ASSERT_TRUE(harness.sync.TailSync(harness.thread.id));
    const PeerSyncState state = harness.store.GetPeerSyncState(harness.thread.id, 1).value();
    EXPECT_EQ(state.phase, PeerSyncPhase::Gap) << "2 is still missing";
    EXPECT_EQ(state.loaded_max_seq, 20u);
    EXPECT_EQ(HeldSeqs(harness), held);
  }
}

// Opening a public chat takes its newest page, whatever is missing below it: its copies are numbered by the sending
// device and leave the account's numbering where it is, and a gap kept in that one holds nothing up.
TEST(ChatSyncTest, OpeningAPublicChatTakesItsNewestPageOverAHole) {
  for (const bool gap_kept : {false, true}) {
    SCOPED_TRACE(gap_kept ? "a gap in the account's numbering" : "nothing in the account's numbering");
    SyncTestHarness harness("hole_public", ThreadChannel::E2ePublic);
    std::vector<uint64_t> held = SeqsFromTo(40, 99);
    held.insert(held.begin(), 1);
    for (const uint64_t seq : held) {
      if (gap_kept) {
        harness.SeedPeerSeq(seq, "text");
      } else {
        ASSERT_TRUE(
            harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(seq, "text"), harness.local_account_id)
                .persisted);
      }
    }
    PeerSyncState kept = DefaultPeerSyncState();
    if (gap_kept) {
      kept.contiguous_peer_seq = 1;
      kept.loaded_min_seq = 1;
      kept.loaded_max_seq = 99;
      kept.phase = PeerSyncPhase::Gap;
      ASSERT_TRUE(harness.store.SetPeerSyncState(harness.thread.id, 1, kept));
    }
    EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 1)->loaded_max_seq, kept.loaded_max_seq);

    const auto peer = std::make_shared<MockChatHistoryPeerClient>();
    peer->SetPeerReachable("account:peer");
    peer->AddDeliveredEnvelope(harness.MakePeerEnvelope(2, "text")); // in the hole: asked for with the gap only
    for (uint64_t seq = 100; seq <= 160; ++seq) {
      peer->AddDeliveredEnvelope(harness.MakePeerEnvelope(seq, "text"));
    }
    harness.sync.SetPeerHistoryClient(peer);
    const auto taken = harness.sync.TailSync(harness.thread.id);
    ASSERT_TRUE(taken) << taken.error().message;
    EXPECT_EQ(taken->ingested, gap_kept ? 51u : 50u);
    if (gap_kept) {
      held.insert(held.begin() + 1, 2);
    }
    const std::vector<uint64_t> newest = SeqsFromTo(111, 160);
    held.insert(held.end(), newest.begin(), newest.end());
    EXPECT_EQ(HeldSeqs(harness), held);
  }
}

// Both sides of a private chat started it over, the other one first: opening it takes what the other has sent since.
TEST(ChatSyncTest, OpeningAChatStartedOverTakesWhatTheOtherSentMeanwhile) {
  SyncTestHarness harness("open_started_over");
  const auto peer = std::make_shared<AnsweringPeer>(harness, 5, kWholePage, 2);
  harness.sync.SetPeerHistoryClient(peer);
  PeerSyncState marked = DefaultPeerSyncState();
  marked.phase = PeerSyncPhase::Compromised;
  ASSERT_TRUE(harness.store.SetPeerSyncState(harness.thread.id, 1, marked));
  EXPECT_FALSE(harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(1, "one", 2), harness.local_account_id)
                   .persisted);
  EXPECT_FALSE(harness.sync.TailSync(harness.thread.id));
  ASSERT_TRUE(pp::conversation::EpochBumpCoordinator(harness.store).StartNewSecureChat(harness.thread.id));

  const auto taken = harness.sync.TailSync(harness.thread.id);

  ASSERT_TRUE(taken) << taken.error().message;
  EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(1, 5));
  EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 2)->phase, PeerSyncPhase::Ok);
}

// A chat that follows the other side on a later message than its first has the ones before it on a scroll up.
TEST(ChatSyncTest, AChatThatFollowedOnALaterMessageTakesTheOnesBeforeOnAScroll) {
  SyncTestHarness harness("follow_later");
  const auto peer = std::make_shared<AnsweringPeer>(harness, 4, kWholePage, 2);
  harness.sync.SetPeerHistoryClient(peer);
  ASSERT_TRUE(harness.receive_pipeline.ProcessEnvelope(harness.MakePeerEnvelope(4, "four", 2), harness.local_account_id)
                  .persisted);
  ASSERT_EQ(harness.store.GetChatTargetSessionEpoch(harness.thread.id).valueOr(0), 2u);

  ASSERT_TRUE(harness.sync.TailSync(harness.thread.id));
  ASSERT_TRUE(harness.sync.ScrollBackfill(harness.thread.id));

  EXPECT_EQ(HeldSeqs(harness), SeqsFromTo(1, 4));
  EXPECT_EQ(harness.store.GetPeerSyncState(harness.thread.id, 2)->phase, PeerSyncPhase::Ok);
}
