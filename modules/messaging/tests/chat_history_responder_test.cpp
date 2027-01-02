#include "core/people/DevicePeerId.h"
#include "core/crypto/CryptoConstants.h"
#include "core/crypto/CryptoUtil.h"
#include "messaging/ChatHistoryResponder.h"
#include "messaging/EditMessage.h"
#include "messaging/RelayReceivePipeline.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "delivery/E2eRelayPayloadCodec.h"
#include "delivery/EnvelopeSigner.h"
#include "delivery/SenderCardEntry.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "messaging/testing/TestAccount.h"
#include "delivery/ChatPayloadCodec.h"
#include "delivery/PeerRequestAuth.h"
#include "delivery/types/MessagingJson.h"
#include "delivery/types/MessagingLimits.h"
#include "delivery/types/ReactionTypes.h"
#include "delivery/types/RelayStreamKey.h"
#include "core/people/PeerSigningKeyStore.h"
#include "common/Utilities.h"

#include <algorithm>
#include <filesystem>
#include <gtest/gtest.h>
#include <limits>
#include <numeric>
#include <optional>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace {

using namespace pp::messaging;

ByteVector TestDek() {
  ByteVector dek(kDataEncryptionKeySize);
  for (size_t i = 0; i < dek.size(); ++i) {
    dek[i] = static_cast<uint8_t>(0xa0 + i);
  }
  return dek;
}

class ResponderHarness {
public:
  explicit ResponderHarness(const std::string& suffix, ThreadChannel chat = ThreadChannel::E2e)
      : data_dir(std::filesystem::temp_directory_path() /
                 ("pp_comms_chat_history_" + suffix + "_" + util::GenerateUuid())),
        store(),
        local(test::TestAccount::Make()),
        psk_store(store),
        requester(test::TestAccount::Make()),
        keys_resolver(keys) {
    std::filesystem::remove_all(data_dir);
    if (!psk_store.SetDek(TestDek()) || !store.SetDek(TestDek())) {
      throw std::runtime_error("dek setup failed");
    }
    requester_account = requester.account_id;
    PeerSigningKeyRecord record;
    record.signing_public_key_b64 = requester.TypedSigningPublicB64();
    record.source = "test";
    keys.Put("account", requester_account, record);

    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = requester_account;
    target.channel = chat;
    auto created = store.FindOrCreateDirectThread(target, "contact-peer", "Peer");
    if (!created) {
      throw std::runtime_error("thread create failed");
    }
    thread = *created;

    PeerSessionRecord psk;
    psk.key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(thread));
    psk.session_epoch = 1;
    const auto master = HexToBytes("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    if (!master) {
      throw std::runtime_error("psk bytes");
    }
    psk.master_psk_b64 = Base64Encode(*master);
    psk.psk_verified_at = 1;
    if (!psk_store.Save(psk)) {
      throw std::runtime_error("psk save");
    }
  }

  void SeedOutbound(uint64_t seq, const std::string& text) {
    ThreadMessage message;
    message.id = "out-" + std::to_string(seq);
    message.thread_id = thread.id;
    message.sender_contact_id = kLocalSelfContactId;
    message.text = text;
    message.timestamp = static_cast<int64_t>(seq);
    message.delivery = MessageDelivery::Relayed;
    message.relay_visible = true;
    message.transport = MessageTransport::Local;
    message.sender_seq = seq;
    message.session_epoch = 1;
    if (!store.AppendMessage(message)) {
      throw std::runtime_error("append failed");
    }
  }

  /** A history request from the requester, signed as it would send it (PeerRequestAuth). */
  ChatHistoryRequest SignedRequest(int64_t now_ms = util::NowUnixMs(), const std::string& order = "asc",
                                   std::optional<uint64_t> min_seq = {}, std::optional<uint64_t> max_seq = {}) {
    ChatHistoryRequest request;
    request.requester_identity_kind = "account";
    request.requester_identity_value = requester_account;
    request.peer_identity_kind = "account";
    request.peer_identity_value = local.account_id;
    request.channel = thread.channel;
    request.session_epoch = 1;
    request.limit = 10;
    request.order = order;
    request.min_sender_seq = min_seq;
    request.max_sender_seq = max_seq;
    auto signed_ok =
        PeerRequestAuth::Sign(request, requester_account, *DevicePeerIdFromKey(requester.DevicePublicB64()), now_ms,
                              [this](const std::vector<uint8_t>& bytes) { return requester.Sign(bytes); });
    if (!signed_ok) {
      throw std::runtime_error("sign request");
    }
    return request;
  }

  Roe<ChatHistoryResponse> Serve(const ChatHistoryRequest& request, const std::string& remote_peer_id,
                                 size_t max_page_bytes = 256 * 1024) {
    return ChatHistoryResponder::Serve(
        store, psk_store, request, local.account_id, local.device.peer_id,
        [this](const std::vector<uint8_t>& bytes) { return local.device.Sign(bytes); }, own_card_at, remote_peer_id,
        keys_resolver, util::NowUnixMs(), max_page_bytes);
  }

  /** What the served envelopes name as our newest card (0: none). */
  int64_t own_card_at = 0;
  std::filesystem::path data_dir;
  InMemoryConversationStore store;
  test::TestAccount local;
  InMemoryPeerSessions psk_store;
  test::TestAccount requester;
  PeerSigningKeyStore keys;
  PeerSigningKeyResolver keys_resolver;
  std::string requester_account;
  Thread thread;
};

/** The numbers of a page's messages, as they go out. */
std::vector<uint64_t> SeqsOf(const ChatHistoryResponse& page) {
  std::vector<uint64_t> seqs;
  for (const RelayEnvelope& envelope : page.messages) {
    seqs.push_back(envelope.sender_seq);
  }
  return seqs;
}

} // namespace

TEST(ChatHistoryResponderTest, ServesSignedOutboundRows) {
  ResponderHarness harness("serve");
  harness.SeedOutbound(1, "hello");
  harness.SeedOutbound(2, "world");

  const ChatHistoryRequest request = harness.SignedRequest();
  auto response = harness.Serve(request, request.requester_peer_id);
  ASSERT_TRUE(static_cast<bool>(response));
  ASSERT_EQ(response->messages.size(), 2u);
  EXPECT_EQ(response->messages[0].sender_seq, 1u);
  EXPECT_EQ(response->messages[1].sender_seq, 2u);
  const SignedReceipt verified =
      EnvelopeSigner::Receive(response->messages[0], test::TypedSigningB64(harness.local.device.signing_public));
  EXPECT_TRUE(verified.accepted()) << verified.detail;
}

TEST(ChatHistoryResponderTest, ServedEnvelopesNameOurNewestCardAndAreSignedOverIt) {
  ResponderHarness harness("names_card");
  harness.SeedOutbound(1, "hello");
  const auto served = [&harness]() {
    const ChatHistoryRequest request = harness.SignedRequest();
    return harness.Serve(request, request.requester_peer_id).value().messages.front();
  };
  EXPECT_FALSE(SenderCardOf(served().ext)) << "no card of ours is held";
  harness.own_card_at = 1'762'646'400'000;
  const RelayEnvelope envelope = served();
  EXPECT_EQ(envelope.body.e2e.sender_card_at, std::optional<int64_t>(harness.own_card_at));
  EXPECT_EQ(SenderCardOf(envelope.ext), std::optional<int64_t>(harness.own_card_at));
  EXPECT_TRUE(EnvelopeSigner::Receive(envelope, test::TypedSigningB64(harness.local.device.signing_public)).accepted());
}

// What a page holds and in which order: what follows a number from that number on in a private chat, the newest page
// oldest first, what is older than a number newest first, a range as asked. The cursor goes on from there.
TEST(ChatHistoryResponderTest, APageGoesOutInTheOrderItIsTaken) {
  using Seq = std::optional<uint64_t>;
  constexpr uint64_t kMost = std::numeric_limits<uint64_t>::max();
  struct Case {
    std::string asked;
    std::string order;
    Seq min;
    Seq max;
    std::vector<uint64_t> served; // ten a page at the most
    bool has_more;
    Seq next_min;
    Seq next_max;
  };
  const std::vector<uint64_t> up = {3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  const std::vector<uint64_t> down(up.rbegin(), up.rend());
  const std::vector<uint64_t> first = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  const std::vector<uint64_t> newest = {5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
  const std::vector<Case> private_chat = {
      {"after a number", "desc", 3, {}, up, true, 13, {}},
      {"after a number, oldest first", "asc", 3, {}, up, true, 13, {}},
      {"the last after a number", "desc", 13, {}, {13, 14}, false, 15, {}},
      {"after the last", "desc", 15, {}, {}, false, {}, {}},
      {"from number 0", "desc", 0, {}, first, true, 11, {}},
      {"from the type's most", "desc", kMost, {}, {}, false, {}, {}},
  };
  const std::vector<Case> public_chat = {
      {"the newest after a number", "desc", 3, {}, newest, true, {}, 4},
      {"after a number, oldest first", "asc", 3, {}, up, true, 13, {}},
      {"the last after a number", "desc", 13, {}, {13, 14}, false, {}, 12},
      {"after the last", "desc", 15, {}, {}, false, {}, {}},
  };
  const std::vector<Case> either = {
      {"the newest", "desc", {}, {}, newest, true, {}, 4},
      {"from the start", "asc", {}, {}, first, true, 11, {}},
      {"older than a number", "desc", {}, 12, down, true, {}, 2},
      {"a range, newest first", "desc", 3, 12, down, false, {}, 2},
      {"a range, oldest first", "asc", 3, 12, up, false, 13, {}},
  };
  for (const auto& [channel, own] :
       {std::pair{ThreadChannel::E2e, &private_chat}, std::pair{ThreadChannel::E2ePublic, &public_chat}}) {
    ResponderHarness harness("order", channel);
    for (uint64_t seq = 1; seq <= 14; ++seq) {
      harness.SeedOutbound(seq, "text");
    }
    for (const std::vector<Case>* cases : {own, &either}) {
      for (const Case& c : *cases) {
        SCOPED_TRACE((channel == ThreadChannel::E2e ? "private: " : "public: ") + c.asked);
        const ChatHistoryRequest request = harness.SignedRequest(util::NowUnixMs(), c.order, c.min, c.max);
        const auto page = harness.Serve(request, request.requester_peer_id);
        ASSERT_TRUE(page) << page.error().message;
        EXPECT_EQ(SeqsOf(*page), c.served);
        EXPECT_EQ(page->has_more, c.has_more);
        EXPECT_EQ(page->cursor.next_min_sender_seq, c.next_min);
        EXPECT_EQ(page->cursor.next_max_sender_seq, c.next_max);
      }
    }
  }
}

// A private chat's page has what went out: not a message that failed, nor one still waiting. It is as full as there are
// such messages for it. A public chat's has every one.
TEST(ChatHistoryResponderTest, APrivateChatsPageHasWhatWentOut) {
  using Seq = std::optional<uint64_t>;
  const struct {
    std::string asked;
    std::string order;
    Seq min;
    Seq max;
    std::vector<uint64_t> served; // ten a page at the most
    bool has_more;
  } rows[] = {
      {"oldest first", "asc", 1, {}, {1, 4, 5, 6, 7, 8, 9, 10, 12, 13}, true},
      {"on from there", "asc", 13, {}, {13, 14}, false},
      {"a range", "asc", 1, 5, {1, 4, 5}, false},
      {"between two", "asc", 1, 4, {1, 4}, false},
      {"the newest", "desc", {}, {}, {4, 5, 6, 7, 8, 9, 10, 12, 13, 14}, true},
      {"older than a number", "desc", {}, 11, {10, 9, 8, 7, 6, 5, 4, 1}, false},
  };
  ResponderHarness chat("went_out");
  ResponderHarness open("went_out_public", ThreadChannel::E2ePublic);
  for (ResponderHarness* harness : {&chat, &open}) {
    for (uint64_t seq = 1; seq <= 15; ++seq) {
      harness->SeedOutbound(seq, "text");
    }
    for (const auto& [seq, delivery] :
         {std::pair{2, MessageDelivery::Failed}, std::pair{3, MessageDelivery::Pending},
          std::pair{11, MessageDelivery::Failed}, std::pair{15, MessageDelivery::Pending}}) {
      ASSERT_TRUE(harness->store.UpdateMessageDelivery(harness->thread.id, "out-" + std::to_string(seq), delivery,
                                                       std::nullopt, false));
    }
  }
  for (const auto& row : rows) {
    SCOPED_TRACE(row.asked);
    const ChatHistoryRequest request = chat.SignedRequest(util::NowUnixMs(), row.order, row.min, row.max);
    const auto page = chat.Serve(request, request.requester_peer_id);
    ASSERT_TRUE(page) << page.error().message;
    EXPECT_EQ(SeqsOf(*page), row.served);
    EXPECT_EQ(page->has_more, row.has_more);
  }
  const ChatHistoryRequest request = open.SignedRequest(util::NowUnixMs(), "asc", 1, 5);
  EXPECT_EQ(SeqsOf(open.Serve(request, request.requester_peer_id).value()), (std::vector<uint64_t>{1, 2, 3, 4, 5}));
}

// A page ends before the message that would take it past what its channel takes, and the next one starts there: what a
// requester asks from a page's end on brings every message, whichever way it asks.
TEST(ChatHistoryResponderTest, APageStaysWithinItsBytesAndTheNextGoesOnFromIt) {
  constexpr size_t kPageBytes = 256 * 1024;
  constexpr uint64_t kMessages = 12;
  ResponderHarness harness("pages");
  for (uint64_t seq = 1; seq <= kMessages; ++seq) {
    harness.SeedOutbound(seq, std::string(seq % 3 == 0 ? 40 : kMaxSentTextBytes, 'a'));
  }
  struct Case {
    std::string asked;
    std::string order;
    std::optional<uint64_t> min;
    std::optional<uint64_t> max;
    bool goes_up;
  };
  const std::vector<Case> cases = {{"from the start", "asc", {}, {}, true},
                                   {"after a number", "desc", 1, {}, true},
                                   {"the newest, then older", "desc", {}, {}, false},
                                   {"older than a number", "desc", {}, kMessages, false}};
  for (const Case& c : cases) {
    SCOPED_TRACE(c.asked);
    std::vector<uint64_t> served;
    std::optional<uint64_t> min_seq = c.min;
    std::optional<uint64_t> max_seq = c.max;
    bool more = true;
    size_t pages = 0;
    for (; more && pages < kMessages; ++pages) {
      const bool newest = !c.goes_up && !max_seq;
      const ChatHistoryRequest request = harness.SignedRequest(util::NowUnixMs(), c.order, min_seq, max_seq);
      const auto page = harness.Serve(request, request.requester_peer_id, kPageBytes);
      ASSERT_TRUE(page) << page.error().message;
      ASSERT_FALSE(page->messages.empty());
      EXPECT_LE(DumpJson(ChatHistoryResponseToJson(*page)).size(), kPageBytes);
      std::vector<uint64_t> seqs = SeqsOf(*page);
      if (newest) {
        std::ranges::reverse(seqs); // it goes out oldest first
      }
      served.insert(served.end(), seqs.begin(), seqs.end());
      min_seq = page->cursor.next_min_sender_seq;
      max_seq = page->cursor.next_max_sender_seq;
      more = page->has_more;
    }
    EXPECT_FALSE(more);
    EXPECT_GT(pages, 1u);
    std::vector<uint64_t> all(kMessages);
    std::iota(all.begin(), all.end(), 1);
    if (!c.goes_up) {
      std::ranges::reverse(all);
    }
    EXPECT_EQ(served, all);
  }
}

// The bytes are counted as the page is sent: a page of exactly its size is whole, one byte less leaves its last out.
TEST(ChatHistoryResponderTest, APageIsCountedAsItIsSent) {
  ResponderHarness harness("exact");
  harness.own_card_at = util::NowUnixMs(); // the entry that names it is counted too
  for (uint64_t seq = 1; seq <= 4; ++seq) {
    harness.SeedOutbound(seq, "text");
  }
  const ChatHistoryRequest request = harness.SignedRequest();
  const auto whole = harness.Serve(request, request.requester_peer_id);
  ASSERT_TRUE(whole);
  ASSERT_EQ(whole->messages.size(), 4u);
  EXPECT_FALSE(whole->has_more);
  const size_t sent = DumpJson(ChatHistoryResponseToJson(*whole)).size();
  // The cursor is counted at its longest, so a page may end a little early, never late.
  constexpr size_t kSlack = 64;
  const auto fits = harness.Serve(request, request.requester_peer_id, sent + kSlack);
  ASSERT_TRUE(fits);
  EXPECT_EQ(fits->messages.size(), 4u);
  const auto short_page = harness.Serve(request, request.requester_peer_id, sent - 1);
  ASSERT_TRUE(short_page);
  EXPECT_EQ(short_page->messages.size(), 3u);
  EXPECT_TRUE(short_page->has_more);
}

// A page is never empty while there is more: one message goes at least, and one at its largest fits a page.
TEST(ChatHistoryResponderTest, AMessageAtItsLargestFitsAPage) {
  constexpr size_t kPageBytes = 256 * 1024;
  ResponderHarness harness("largest");
  harness.own_card_at = util::NowUnixMs();
  const auto row = [&harness](uint64_t seq, size_t value_bytes) {
    ThreadMessage message;
    message.id = "out-" + std::to_string(seq);
    message.thread_id = harness.thread.id;
    message.sender_contact_id = kLocalSelfContactId;
    message.content_type = ChatContentType::Annotation;
    message.target_message_id = "out-0";
    message.payload_json = BuildReactionPayloadJson(kAnnotationTypeEdit, "out-0", std::string(value_bytes, 'a'));
    message.timestamp = 1;
    message.sender_seq = seq;
    message.session_epoch = 1;
    return message;
  };
  // The most that is sealed for one message, whatever its kind.
  const size_t around = ChatPayloadCodec::EncodeToRow(row(1, 1024)).value().size() - 1024;
  for (const uint64_t seq : {1u, 2u}) {
    const ThreadMessage largest = row(seq, kMaxE2ePlaintextBytes - around);
    ASSERT_EQ(ChatPayloadCodec::EncodeToRow(largest).value().size(), kMaxE2ePlaintextBytes);
    ASSERT_TRUE(harness.store.AppendMessage(largest));
  }
  const ChatHistoryRequest request = harness.SignedRequest();
  const auto page = harness.Serve(request, request.requester_peer_id, kPageBytes);
  ASSERT_TRUE(page) << page.error().message;
  ASSERT_EQ(page->messages.size(), 1u);
  EXPECT_TRUE(page->has_more);
  EXPECT_LE(DumpJson(ChatHistoryResponseToJson(*page)).size(), kPageBytes);
  EXPECT_GT(page->messages.front().body.e2e.payload_b64.size(), kMaxE2ePlaintextBytes);

  const auto least = harness.Serve(request, request.requester_peer_id, 1);
  ASSERT_TRUE(least);
  EXPECT_EQ(least->messages.size(), 1u);
  EXPECT_TRUE(least->has_more);
}

// A message deleted on this device is never served again: its seq carries a retract aimed at itself, so the
// requester's gap closes; an annotation is served as an annotation (so a missed retract can be repaired).
TEST(ChatHistoryResponderTest, DeletedRowsServeAPlaceholderAndAnnotationsStayAnnotations) {
  ResponderHarness harness("deleted");
  harness.SeedOutbound(1, "hello");
  harness.SeedOutbound(2, "world");
  {
    ThreadMessage reaction;
    reaction.id = "out-3";
    reaction.thread_id = harness.thread.id;
    reaction.sender_contact_id = kLocalSelfContactId;
    reaction.content_type = ChatContentType::Annotation;
    reaction.target_message_id = "out-2";
    reaction.payload_json = R"({"annotation_type":"reaction","target_message_id":"out-2","value":"x"})";
    reaction.text = "x";
    reaction.timestamp = 3;
    reaction.delivery = MessageDelivery::Relayed;
    reaction.relay_visible = true;
    reaction.transport = MessageTransport::Local;
    reaction.sender_seq = 3;
    reaction.session_epoch = 1;
    ASSERT_TRUE(harness.store.AppendMessage(reaction)); // annotations are not re-sent as text
  }
  auto deleted = harness.store.DeleteMessageContent(harness.thread.id, "out-1");
  ASSERT_TRUE(deleted);
  ASSERT_TRUE(*deleted);

  const ChatHistoryRequest request = harness.SignedRequest();
  auto response = harness.Serve(request, request.requester_peer_id);
  ASSERT_TRUE(static_cast<bool>(response));
  ASSERT_EQ(response->messages.size(), 3u);
  EXPECT_EQ(response->messages[0].sender_seq, 1u); // the placeholder (content checked on the receive side)
  EXPECT_EQ(response->messages[0].message_id, "out-1");
  EXPECT_EQ(response->messages[1].sender_seq, 2u);
  EXPECT_EQ(response->messages[2].sender_seq, 3u);
}

TEST(ChatHistoryResponderTest, RejectsNonParticipantRequester) {
  ResponderHarness harness("reject");
  ChatHistoryRequest request = harness.SignedRequest();
  auto deleted = harness.store.DeleteThread(harness.thread.id); // the signer has no thread with us
  ASSERT_TRUE(deleted && *deleted);
  auto response = harness.Serve(request, request.requester_peer_id);
  EXPECT_FALSE(static_cast<bool>(response));
}

// The requester is who signed, on the link it signed for, recently — never who the body names.
TEST(ChatHistoryResponderTest, ServesOnlyASignedRequestOnItsOwnLink) {
  ResponderHarness harness("auth");
  harness.SeedOutbound(1, "hello");
  const ChatHistoryRequest signed_request = harness.SignedRequest();
  ASSERT_TRUE(harness.Serve(signed_request, signed_request.requester_peer_id));

  EXPECT_FALSE(harness.Serve(signed_request, "QmSomeOtherPeer")) << "another link";

  ChatHistoryRequest unsigned_request = signed_request;
  unsigned_request.signature.clear();
  EXPECT_FALSE(harness.Serve(unsigned_request, signed_request.requester_peer_id)) << "unsigned";

  ChatHistoryRequest widened = signed_request;
  widened.limit = 500;
  EXPECT_FALSE(harness.Serve(widened, signed_request.requester_peer_id)) << "changed after signing";

  const ChatHistoryRequest old = harness.SignedRequest(util::NowUnixMs() - 2 * PeerRequestAuth::kMaxSkewMs);
  EXPECT_FALSE(harness.Serve(old, old.requester_peer_id)) << "stale";
}

// The served copies are addressed to the account that signed the request: the body's requester_identity_value is
// signed, but nothing binds it to the signer, so naming another account there never has us address our chat's copies
// (signed by this device) to that account's stream.
TEST(ChatHistoryResponderTest, ServedCopiesAreAddressedToTheAccountThatSigned) {
  ResponderHarness harness("addressed");
  harness.SeedOutbound(1, "hello");
  ChatHistoryRequest request = harness.SignedRequest();
  request.requester_identity_value = "account:someone-else";
  ASSERT_TRUE(
      PeerRequestAuth::Sign(request, harness.requester_account, request.requester_peer_id, util::NowUnixMs(),
                            [&harness](const std::vector<uint8_t>& bytes) { return harness.requester.Sign(bytes); }));

  auto response = harness.Serve(request, request.requester_peer_id);
  ASSERT_TRUE(response) << response.error().message;
  ASSERT_EQ(response->messages.size(), 1u);
  EXPECT_EQ(response->messages[0].recipient_account_id, harness.requester_account);
  EXPECT_EQ(response->messages[0].stream_key,
            BuildCanonicalRelayStreamKey(harness.local.account_id, harness.requester_account, ThreadChannel::E2e, 1));
}

// ---- Editing a sent message: what history serves of an edited message ----

namespace {

constexpr int64_t kSentAt = 1'000'000;
constexpr int64_t kMinute = 60'000;

/** Our row at `seq`, sent at `at`. */
ThreadMessage OurRow(const Thread& thread, uint64_t seq, int64_t at) {
  ThreadMessage message;
  message.id = "out-" + std::to_string(seq);
  message.thread_id = thread.id;
  message.sender_contact_id = kLocalSelfContactId;
  message.timestamp = at;
  message.delivery = MessageDelivery::Relayed;
  message.relay_visible = true;
  message.transport = MessageTransport::Local;
  message.sender_seq = seq;
  message.session_epoch = 1;
  return message;
}

/** Our edit row of `target` at `seq`, as SendEdit stores it. */
ThreadMessage OurEdit(const Thread& thread, uint64_t seq, const std::string& target, const std::string& text,
                      int64_t at) {
  ThreadMessage edit = OurRow(thread, seq, at);
  edit.content_type = ChatContentType::Annotation;
  edit.target_message_id = target;
  edit.text = text;
  edit.payload_json = BuildEditPayloadJson(target, text);
  return edit;
}

/** The requester's device: it takes the served envelopes through its own receive pipeline. */
struct Requester {
  explicit Requester(ResponderHarness& h) : roster(store), psk(store) {
    EXPECT_TRUE(psk.SetDek(TestDek()) && store.SetDek(TestDek()));
    DirectChatTarget target;
    target.peer_identity_kind = "account";
    target.peer_identity_value = h.local.account_id;
    target.channel = ThreadChannel::E2e;
    thread = *store.FindOrCreateDirectThread(target, "", "Responder");
    PeerSessionRecord record;
    record.key = E2eRelayPayloadCodec::ChatTargetFromThread(DirectChatTargetOf(thread));
    record.session_epoch = 1;
    record.master_psk_b64 =
        Base64Encode(*HexToBytes("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"));
    record.psk_verified_at = 1;
    EXPECT_TRUE(psk.Save(record));
    pipeline = std::make_unique<RelayReceivePipeline>(store, test::CardsOf({&h.local}), psk,
                                                      test::ReceiveKeysOf(h.requester), roster);
    account = h.requester.account_id;
  }

  void Take(const ChatHistoryResponse& response) {
    for (const RelayEnvelope& envelope : response.messages) {
      EXPECT_TRUE(pipeline->ProcessEnvelope(envelope, account, /*authorized_older_backfill=*/true).persisted)
          << envelope.message_id;
    }
  }

  std::vector<ThreadMessage> Rows() { return store.GetMessages(thread.id).value(); }

  std::optional<ThreadMessage> Row(const std::string& id) {
    auto found = store.GetMessage(thread.id, id);
    return found && *found ? std::optional<ThreadMessage>(**found) : std::nullopt;
  }

  size_t RowsHolding(const std::string& words) {
    size_t n = 0;
    const std::vector<ThreadMessage> rows = Rows();
    for (const ThreadMessage& m : rows) {
      n += m.text.find(words) != std::string::npos || m.payload_json.find(words) != std::string::npos ? 1 : 0;
    }
    return n;
  }

  size_t EditRowsWithText() {
    size_t n = 0;
    const std::vector<ThreadMessage> rows = Rows();
    for (const ThreadMessage& m : rows) {
      n += IsEditAnnotation(m) && !EditTextOf(m).value_or("").empty() ? 1 : 0;
    }
    return n;
  }

  InMemoryConversationStore store;
  InMemoryGroupRosterStore roster;
  InMemoryPeerSessions psk;
  std::unique_ptr<RelayReceivePipeline> pipeline;
  Thread thread;
  std::string account;
};

} // namespace

// An edited message is served as its current text plus the edit row as it was sent (its own id and send time), so the
// requester applies it — however long after the edit the history is fetched — and shows "Edited".
TEST(ChatHistoryResponderTest, AnEditedMessageServesItsTextAndTheEditAsSent) {
  ResponderHarness harness("edited");
  ThreadMessage said = OurRow(harness.thread, 1, kSentAt);
  said.text = "see you at 8";
  ASSERT_TRUE(harness.store.AppendMessage(said));
  const ThreadMessage edit = OurEdit(harness.thread, 2, "out-1", "see you at 9", kSentAt + 3 * kMinute);
  ASSERT_TRUE(harness.store.AppendMessage(edit));
  ASSERT_TRUE(harness.store.UpdateMessage(WithEdit(said, edit)));

  const ChatHistoryRequest request = harness.SignedRequest(); // now: long past the edit's 16 minutes
  auto response = harness.Serve(request, request.requester_peer_id);
  ASSERT_TRUE(response) << response.error().message;
  ASSERT_EQ(response->messages.size(), 2u);
  EXPECT_EQ(response->messages[1].message_id, "out-2");
  EXPECT_EQ(response->messages[1].timestamp, kSentAt + 3 * kMinute) << "never re-stamped";

  Requester requester(harness);
  requester.Take(*response);
  const auto row = requester.Row("out-1");
  ASSERT_TRUE(row);
  EXPECT_EQ(row->text, "see you at 9");
  ASSERT_TRUE(EditMarkOf(*row).has_value());
  EXPECT_EQ(EditMarkOf(*row)->edited_by, "out-2");
}

// Edited twice: only the current version's words go out (the earlier edit row is served blank, for its seq).
TEST(ChatHistoryResponderTest, AMessageEditedTwiceServesOnlyItsCurrentWords) {
  ResponderHarness harness("edited_twice");
  ThreadMessage said = OurRow(harness.thread, 1, kSentAt);
  said.text = "see you at 8";
  ASSERT_TRUE(harness.store.AppendMessage(said));
  const ThreadMessage first = OurEdit(harness.thread, 2, "out-1", "first try", kSentAt + kMinute);
  const ThreadMessage second = OurEdit(harness.thread, 3, "out-1", "second try", kSentAt + 2 * kMinute);
  ASSERT_TRUE(harness.store.AppendMessage(first));
  ASSERT_TRUE(harness.store.AppendMessage(second));
  ASSERT_TRUE(harness.store.UpdateMessage(WithEdit(said, second)));
  ASSERT_EQ(BlankEditRowsFor(harness.store, harness.thread.id, "out-1", "out-3"), 1u);

  const ChatHistoryRequest request = harness.SignedRequest();
  auto response = harness.Serve(request, request.requester_peer_id);
  ASSERT_TRUE(response) << response.error().message;
  ASSERT_EQ(response->messages.size(), 3u) << "every seq filled";

  Requester requester(harness);
  requester.Take(*response);
  EXPECT_EQ(requester.Row("out-1")->text, "second try");
  EXPECT_EQ(requester.EditRowsWithText(), 1u);
  EXPECT_EQ(requester.RowsHolding("first try"), 0u);
}

// Edited, then deleted here: nothing of the edited words is served.
TEST(ChatHistoryResponderTest, AnEditedThenDeletedMessageServesNoEditedWords) {
  ResponderHarness harness("edited_deleted");
  ThreadMessage said = OurRow(harness.thread, 1, kSentAt);
  said.text = "see you at 8";
  ASSERT_TRUE(harness.store.AppendMessage(said));
  const ThreadMessage edit = OurEdit(harness.thread, 2, "out-1", "see you at 9", kSentAt + kMinute);
  ASSERT_TRUE(harness.store.AppendMessage(edit));
  ASSERT_TRUE(harness.store.UpdateMessage(WithEdit(said, edit)));
  ASSERT_TRUE(harness.store.DeleteMessageContent(harness.thread.id, "out-1"));
  (void)BlankEditRowsFor(harness.store, harness.thread.id, "out-1"); // as InboxController::DeleteMessageForMe does

  const ChatHistoryRequest request = harness.SignedRequest();
  auto response = harness.Serve(request, request.requester_peer_id);
  ASSERT_TRUE(response) << response.error().message;

  Requester requester(harness);
  requester.Take(*response);
  EXPECT_EQ(requester.Row("out-1")->content_type, ChatContentType::Deleted);
  EXPECT_EQ(requester.RowsHolding("see you"), 0u);
}
