// The receive pipeline's thread steps on their own (ThreadReceivePipeline), over the stores in memory, with the app's
// ports faked: a direct copy is stored with the row steps on each side of its append, in order; a row the steps refuse
// is not stored, its seq is consumed and the next message is in order; a group copy is read through the group copy
// reader. Envelopes are sealed and signed by delivery's own send code. The paths with messaging's row steps and group
// codec run through its receive pipeline in its tests.
#include "conversation/ThreadReceivePipeline.h"
#include "conversation/EpochBumpCoordinator.h"
#include "conversation/PskSessionCoordinator.h"
#include "conversation/types/E2eIntegrityUtil.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "conversation/testing/InMemoryGroupStores.h"
#include "delivery/EnvelopeSigner.h"
#include "delivery/OutboundMessage.h"
#include "delivery/PskBundleCodec.h"
#include "core/crypto/CryptoUtil.h"
#include "core/people/tests/TestAccount.h"
#include "delivery/PeerSessions.h"

#include "delivery/types/RelayStreamKey.h"
#include "core/directory/DirectoryCodecs.h"
#include "common/Utilities.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

/** The row steps, recorded: each side's call, in order, and whether the row was in the store by then. */
class RecordedRowSteps final : public IInboundRowSteps {
public:
  explicit RecordedRowSteps(const IThreadStore& store) : store_(store) {}

  Roe<void> BeforeAppend(ThreadMessage& row, Pass& pass) override {
    calls.push_back("before " + row.id + (Stored(row) ? " stored" : ""));
    pass.found = std::make_unique<Found>();
    pass.quiet = quiet;
    if (refuse) {
      return Error("over the cap");
    }
    return {};
  }
  void AfterAppend(const ThreadMessage& stored, Pass& pass) override {
    calls.push_back("after " + stored.id + (Stored(stored) ? " stored" : "") + (pass.found ? " found" : ""));
  }

  std::vector<std::string> calls;
  bool refuse = false;
  bool quiet = false;

private:
  bool Stored(const ThreadMessage& row) const {
    auto has = store_.HasMessageId(row.thread_id, row.id);
    return has && *has;
  }

  const IThreadStore& store_;
};

/** A group copy reader that reads every copy as `copy` (the codec is messaging's). */
class FixedGroupCopies final : public IGroupCopyReader {
public:
  Roe<GroupCopyRead> Read(const RelayEnvelope& envelope, const std::string& /*local_account*/,
                          const PeerSessionKey& /*pair_key*/, IPeerSessionStore& /*psk_store*/,
                          const ByteVector& /*kem_private*/, AutoKeyRead* /*read*/) const override {
    ++reads;
    GroupCopyRead read = copy;
    read.message.id = envelope.message_id;
    return read;
  }

  GroupCopyRead copy;
  mutable int reads = 0;
};

/** One account with one device: its stores and, receiving, the thread steps over them. */
struct Side {
  Side() : keys(test::TestAccount::Make()), account(keys.account_id) {
    roster = std::make_unique<InMemoryGroupRosterStore>(store);
    psk = std::make_unique<InMemoryPeerSessions>(store);
    sender = std::make_unique<InboundSender>([this](const std::string& id) -> std::optional<AccountCard> {
      auto found = cards.find(id);
      return found == cards.end() ? std::nullopt : std::optional<AccountCard>(found->second);
    });
    local_keys = LocalKeys{[id = keys.account_id]() -> Roe<std::string> { return id; },
                           [kem = keys.kem_private]() -> Roe<ByteVector> { return kem; },
                           [peer_id = keys.device.peer_id]() -> Roe<std::string> { return peer_id; },
                           [kem = keys.device.kem_private]() -> Roe<ByteVector> { return kem; }};
    rows = std::make_unique<RecordedRowSteps>(store);
    threads = std::make_unique<ThreadReceivePipeline>(store, *sender, *psk, local_keys, *roster, *rows, group_copies);
  }

  void Know(const Side& peer) { cards[peer.account] = peer.keys.DeviceCard(); }

  Thread DirectThreadTo(const Side& peer, const ThreadChannel channel = ThreadChannel::E2ePublic) {
    DirectChatTarget target{.peer_identity_kind = ContactIdKindToString(core::ContactIdKind::Account),
                            .peer_identity_value = peer.account,
                            .channel = channel};
    auto thread = store.FindOrCreateDirectThread(target, "", "peer");
    EXPECT_TRUE(thread);
    return *thread;
  }

  /** `text` to `peer` on `thread`, as a direct send seals and signs it (its account copy). */
  RelayEnvelope Send(const Thread& thread, const Side& peer, const std::string& text) {
    auto appended = AppendOutboundMessage(
        store, store, NewOutboundMessage(thread.id, text, {}, util::GenerateUuid(), util::NowUnixMs()));
    EXPECT_TRUE(appended);
    auto sealed = SealDirectPayload(*appended, DirectChatTargetOf(thread), account, {}, *psk,
                                    [&peer](const PeerSessionKey&) -> Roe<ByteVector> { return peer.keys.kem_public; });
    EXPECT_TRUE(sealed);
    RelayEnvelope envelope =
        BuildDirectEnvelope(*appended, {}, EnvelopeSender{account, keys.device.peer_id}, thread.channel, peer.account,
                            {AccountCopy(*appended, std::move(*sealed))}, NextRelayOrderKey());
    Sign(envelope);
    return envelope;
  }

  void Sign(RelayEnvelope& envelope) const {
    envelope.sender_device = keys.device.peer_id;
    EXPECT_TRUE(
        EnvelopeSigner::Sign(envelope, [&](const std::vector<uint8_t>& bytes) { return keys.device.Sign(bytes); }));
  }

  ThreadReceiveOutcome ReceiveDirect(const RelayEnvelope& envelope) {
    ThreadReceiveOutcome outcome;
    threads->ProcessDirect(SelectRelayCopy(envelope, keys.device.peer_id).value(), account, false,
                           MessageTransport::Relay, outcome);
    return outcome;
  }

  test::TestAccount keys;
  std::string account;
  std::map<std::string, AccountCard> cards;
  InMemoryConversationStore store;
  std::unique_ptr<InMemoryGroupRosterStore> roster;
  std::unique_ptr<InMemoryPeerSessions> psk;
  std::unique_ptr<InboundSender> sender;
  LocalKeys local_keys;
  std::unique_ptr<RecordedRowSteps> rows;
  FixedGroupCopies group_copies;
  std::unique_ptr<ThreadReceivePipeline> threads;
};

class ThreadReceivePipelineTest : public ::testing::Test {
protected:
  void SetUp() override {
    bob_.Know(alice_);
    alices_chat_ = alice_.DirectThreadTo(bob_);
    bobs_chat_ = bob_.DirectThreadTo(alice_).id;
  }

  Side alice_;
  Side bob_;
  Thread alices_chat_;
  std::string bobs_chat_;
};

TEST_F(ThreadReceivePipelineTest, ADirectCopyIsStoredWithTheRowStepsOnEachSideOfItsAppend) {
  const RelayEnvelope envelope = alice_.Send(alices_chat_, bob_, "hello");
  bob_.rows->quiet = true;

  const ThreadReceiveOutcome outcome = bob_.ReceiveDirect(envelope);

  EXPECT_EQ(outcome.decision, IngestDecision::AcceptBootstrap); // the chat's first
  EXPECT_TRUE(outcome.sender_verified);
  EXPECT_TRUE(outcome.persisted);
  EXPECT_EQ(outcome.thread_id, bobs_chat_);
  ASSERT_TRUE(outcome.persisted_message);
  EXPECT_EQ(outcome.persisted_message->text, "hello");
  EXPECT_TRUE(outcome.suppress_inbox_chrome); // what the steps noted
  EXPECT_FALSE(outcome.receive_failure);
  EXPECT_EQ(bob_.rows->calls, (std::vector<std::string>{"before " + envelope.message_id,
                                                        "after " + envelope.message_id + " stored found"}));
}

TEST_F(ThreadReceivePipelineTest, ARowTheStepsRefuseIsNotStoredAndItsSeqIsConsumed) {
  const RelayEnvelope refused = alice_.Send(alices_chat_, bob_, "too many");
  const RelayEnvelope next = alice_.Send(alices_chat_, bob_, "next");
  bob_.rows->refuse = true;

  const ThreadReceiveOutcome outcome = bob_.ReceiveDirect(refused);

  EXPECT_EQ(outcome.decision, IngestDecision::HardReject);
  EXPECT_FALSE(outcome.persisted);
  EXPECT_EQ(outcome.receive_failure, ReceiveFailure::ReactionRejected);
  EXPECT_EQ(outcome.receive_failure_detail, "over the cap");
  EXPECT_EQ(outcome.receive_failure_thread_id, bobs_chat_);
  EXPECT_EQ(bob_.rows->calls, std::vector<std::string>{"before " + refused.message_id}); // no AfterAppend
  auto has = bob_.store.HasMessageId(bobs_chat_, refused.message_id);
  ASSERT_TRUE(has);
  EXPECT_FALSE(*has);

  // Its seq was closed as empty: the next message is in order, not a gap.
  bob_.rows->refuse = false;
  const ThreadReceiveOutcome after = bob_.ReceiveDirect(next);
  EXPECT_EQ(after.decision, IngestDecision::AcceptContiguous);
  EXPECT_TRUE(after.persisted);
}

TEST_F(ThreadReceivePipelineTest, AGroupCopyIsReadThroughTheGroupCopyReader) {
  const std::string group_id = "group-1";
  GroupMetadata metadata;
  metadata.group_id = group_id;
  metadata.owner_identity = alice_.account;
  metadata.title = "group";
  metadata.roster_epoch = 1;
  ASSERT_TRUE(bob_.roster->UpsertMetadata(metadata));
  for (const Side* side : {&alice_, &bob_}) {
    GroupRosterMember member;
    member.member_identity = side->account;
    member.contact_id = side->account;
    member.role = side == &alice_ ? MemberRole::Owner : MemberRole::Member;
    member.joined_at = 1;
    ASSERT_TRUE(bob_.roster->UpsertMember(group_id, member));
  }
  auto group_thread = bob_.store.FindOrCreateGroupThread(group_id, "group", {alice_.account, bob_.account});
  ASSERT_TRUE(group_thread);

  ThreadMessage message;
  message.id = util::GenerateUuid();
  message.text = "to the group";
  message.timestamp = util::NowUnixMs();
  bob_.group_copies.copy.group_id = group_id;
  bob_.group_copies.copy.message = message;
  bob_.group_copies.copy.message.content_type = ChatContentType::Text;
  // A well-formed sealed payload (the fake reader does not open it; messaging's codec seals a group copy).
  const RelayEnvelope sealed = alice_.Send(alices_chat_, bob_, "sealed elsewhere");
  const RelayCopy copy{.session_epoch = 1, .sender_seq = 1, .payload_b64 = sealed.body.e2e.copies.front().payload_b64};
  RelayEnvelope envelope =
      BuildGroupMemberEnvelope(message, {}, EnvelopeSender{alice_.account, alice_.keys.device.peer_id}, group_id,
                               bob_.account, {copy}, NextRelayOrderKey());
  alice_.Sign(envelope);

  ThreadReceiveOutcome outcome;
  bob_.threads->ProcessGroup(SelectRelayCopy(envelope, bob_.keys.device.peer_id).value(), bob_.account, false,
                             MessageTransport::Relay, outcome);

  EXPECT_EQ(bob_.group_copies.reads, 1);
  EXPECT_TRUE(outcome.persisted);
  EXPECT_EQ(outcome.thread_id, group_thread->id);
  ASSERT_TRUE(outcome.persisted_message);
  EXPECT_EQ(outcome.persisted_message->text, "to the group");
  EXPECT_EQ(bob_.rows->calls,
            (std::vector<std::string>{"before " + message.id, "after " + message.id + " stored found"}));
}

/** One device's peer sessions, each look-up counted; `on_load` runs after one, with its count. */
class CountedPeerSessions final : public IPeerSessionStore {
public:
  explicit CountedPeerSessions(IPeerSessionStore& sessions) : sessions_(sessions) {}

  Roe<std::optional<PeerSessionRecord>> Load(const PeerSessionKey& key) const override {
    auto loaded = sessions_.Load(key);
    ++loads;
    if (on_load) {
      on_load(loads);
    }
    return loaded;
  }
  Roe<std::vector<PeerSessionRecord>> List() const override { return sessions_.List(); }
  Roe<void> Save(const PeerSessionRecord& record) override { return sessions_.Save(record); }
  Roe<uint64_t> AllocateSenderSeq(const PeerSessionKey& key) override { return sessions_.AllocateSenderSeq(key); }

  mutable int loads = 0;
  std::function<void(int)> on_load;

private:
  IPeerSessionStore& sessions_;
};

constexpr uint32_t kLastEpoch = std::numeric_limits<uint32_t>::max();
/** Look-ups of a session for one private copy: the envelope's key alone, and with the later epoch's key before it. */
constexpr int kNoLaterKeyTried = 1;
constexpr int kLaterKeyTried = 2;

/** A private chat between two accounts that hold one key, each with a message of the other's read. */
class StartedOverChatTest : public ::testing::Test {
protected:
  void SetUp() override {
    alice_.Know(bob_);
    bob_.Know(alice_);
    alices_chat_ = alice_.DirectThreadTo(bob_, ThreadChannel::E2e);
    bobs_chat_ = bob_.DirectThreadTo(alice_, ThreadChannel::E2e);
    auto key = PskSessionCoordinator(alice_.store, *alice_.psk).EnsureGenerated(alices_chat_.id);
    ASSERT_TRUE(key);
    ASSERT_TRUE(PskSessionCoordinator(bob_.store, *bob_.psk).ImportRawBase64(bobs_chat_.id, key->master_psk_b64));
    ExpectBobReads("before");
    ExpectAliceReads("before, too");
  }

  static void StartOver(Side& side, const Thread& chat) {
    ASSERT_TRUE(EpochBumpCoordinator(side.store).StartNewSecureChat(chat.id));
  }
  static uint32_t EpochOf(const Side& side, const Thread& chat) {
    return side.store.GetChatTargetSessionEpoch(chat.id).valueOr(0);
  }
  static std::vector<std::string> TextsOf(const Side& side, const Thread& chat) {
    std::vector<std::string> texts;
    const auto rows = side.store.GetMessages(chat.id);
    if (rows) {
      for (const ThreadMessage& row : *rows) {
        texts.push_back(row.text);
      }
    }
    return texts;
  }
  static bool Holds(const Side& side, const Thread& chat, const std::string& text) {
    const std::vector<std::string> texts = TextsOf(side, chat);
    return std::ranges::find(texts, text) != texts.end();
  }

  void ExpectBobReads(const std::string& text) {
    const ThreadReceiveOutcome outcome = bob_.ReceiveDirect(alice_.Send(alices_chat_, bob_, text));
    EXPECT_TRUE(outcome.persisted) << text << ": " << outcome.receive_failure_detail;
    EXPECT_TRUE(Holds(bob_, bobs_chat_, text));
  }
  void ExpectAliceReads(const std::string& text) {
    const ThreadReceiveOutcome outcome = alice_.ReceiveDirect(bob_.Send(bobs_chat_, alice_, text));
    EXPECT_TRUE(outcome.persisted) << text << ": " << outcome.receive_failure_detail;
    EXPECT_TRUE(Holds(alice_, alices_chat_, text));
  }

  /** Bob's chat refuses `envelope` after `loads` look-ups, and nothing of it is kept: epoch, rows and mark as before. */
  void ExpectBobRefuses(const RelayEnvelope& envelope, const int loads) {
    const uint32_t epoch = EpochOf(bob_, bobs_chat_);
    const std::vector<std::string> texts = TextsOf(bob_, bobs_chat_);
    const bool marked = IsE2eThreadCompromised(bob_.store, bobs_chat_.id);
    CountedPeerSessions sessions(*bob_.psk);
    const ThreadReceiveOutcome outcome = BobReceivesOver(sessions, envelope);
    EXPECT_EQ(outcome.decision, IngestDecision::HardReject);
    EXPECT_FALSE(outcome.persisted);
    EXPECT_EQ(outcome.receive_failure, ReceiveFailure::DecryptFailed);
    EXPECT_EQ(sessions.loads, loads);
    EXPECT_EQ(EpochOf(bob_, bobs_chat_), epoch);
    EXPECT_EQ(TextsOf(bob_, bobs_chat_), texts);
    EXPECT_EQ(IsE2eThreadCompromised(bob_.store, bobs_chat_.id), marked);
  }
  ThreadReceiveOutcome BobReceivesOver(IPeerSessionStore& sessions, const RelayEnvelope& envelope) {
    ThreadReceivePipeline threads(bob_.store, *bob_.sender, sessions, bob_.local_keys, *bob_.roster, *bob_.rows,
                                  bob_.group_copies);
    ThreadReceiveOutcome outcome;
    threads.ProcessDirect(SelectRelayCopy(envelope, bob_.keys.device.peer_id).value(), bob_.account, false,
                          MessageTransport::Relay, outcome);
    return outcome;
  }
  static void Mark(Side& side, const Thread& chat) {
    const uint32_t epoch = EpochOf(side, chat);
    auto state = side.store.GetPeerSyncState(chat.id, epoch);
    ASSERT_TRUE(state);
    PeerSyncState marked = *state;
    marked.phase = PeerSyncPhase::Compromised;
    ASSERT_TRUE(side.store.SetPeerSyncState(chat.id, epoch, marked));
  }
  static void MoveTo(Side& side, const Thread& chat, const uint32_t epoch) {
    ASSERT_TRUE(side.store.AdoptChatTargetEpoch(chat.id, epoch));
  }

  Side alice_;
  Side bob_;
  Thread alices_chat_;
  Thread bobs_chat_;
};

TEST_F(StartedOverChatTest, TheOtherSideFollowsOnTheFirstMessageAndBothReadEachOther) {
  Mark(alice_, alices_chat_);
  StartOver(alice_, alices_chat_);
  EXPECT_FALSE(IsE2eThreadCompromised(alice_.store, alices_chat_.id));

  const ThreadReceiveOutcome outcome = bob_.ReceiveDirect(alice_.Send(alices_chat_, bob_, "started over"));

  EXPECT_EQ(outcome.decision, IngestDecision::AcceptEpochAdvance);
  EXPECT_TRUE(outcome.persisted);
  EXPECT_EQ(EpochOf(bob_, bobs_chat_), 2u);
  ExpectBobReads("and on");
  const RelayEnvelope answer = bob_.Send(bobs_chat_, alice_, "an answer");
  EXPECT_EQ(answer.session_epoch, 2u);
  EXPECT_EQ(answer.sender_seq, 1u); // a new epoch numbers from 1
  EXPECT_TRUE(alice_.ReceiveDirect(answer).persisted);
  EXPECT_EQ(EpochOf(alice_, alices_chat_), 2u);
  EXPECT_FALSE(IsE2eThreadCompromised(bob_.store, bobs_chat_.id));
  // The key is the one both hold: nothing of it changed.
  EXPECT_EQ(PskSessionCoordinator(bob_.store, *bob_.psk).GetExportView(bobs_chat_.id)->master_psk_b64,
            PskSessionCoordinator(alice_.store, *alice_.psk).GetExportView(alices_chat_.id)->master_psk_b64);
}

TEST_F(StartedOverChatTest, WhatWasNotSentYetAtTheEpochLeftIsCancelled) {
  const RelayEnvelope unsent = bob_.Send(bobs_chat_, alice_, "not sent yet");
  ASSERT_TRUE(Holds(bob_, bobs_chat_, "not sent yet"));
  StartOver(alice_, alices_chat_);

  ExpectBobReads("started over");

  EXPECT_FALSE(Holds(bob_, bobs_chat_, "not sent yet"));
  // Had it left all the same, it is of an epoch the other side left.
  EXPECT_EQ(alice_.ReceiveDirect(unsent).decision, IngestDecision::HardReject);
  EXPECT_FALSE(Holds(alice_, alices_chat_, "not sent yet"));
  EXPECT_FALSE(IsE2eThreadCompromised(alice_.store, alices_chat_.id));
}

TEST_F(StartedOverChatTest, AMessageOfTheEpochLeftIsRefusedAfterTheMove) {
  const RelayEnvelope late = alice_.Send(alices_chat_, bob_, "late");
  StartOver(alice_, alices_chat_);
  ExpectBobReads("started over");

  EXPECT_EQ(bob_.ReceiveDirect(late).decision, IngestDecision::HardReject);

  EXPECT_FALSE(Holds(bob_, bobs_chat_, "late"));
  EXPECT_EQ(EpochOf(bob_, bobs_chat_), 2u);
  ExpectBobReads("and on");
}

TEST_F(StartedOverChatTest, AMarkedChatFollowsNobody) {
  Mark(bob_, bobs_chat_);
  StartOver(alice_, alices_chat_);

  ExpectBobRefuses(alice_.Send(alices_chat_, bob_, "started over"), kNoLaterKeyTried);

  EXPECT_TRUE(IsE2eThreadCompromised(bob_.store, bobs_chat_.id));
}

TEST_F(StartedOverChatTest, APausedChatFollowsNobody) {
  ASSERT_TRUE(EpochBumpCoordinator(bob_.store).PauseOnly(bobs_chat_.id));
  StartOver(alice_, alices_chat_);

  ExpectBobRefuses(alice_.Send(alices_chat_, bob_, "started over"), kNoLaterKeyTried);

  EXPECT_EQ(bob_.store.GetPeerSyncState(bobs_chat_.id, 1)->user_resolution, "pause_only");
}

TEST_F(StartedOverChatTest, AChatMarkedWhileItsCopyIsReadDoesNotFollow) {
  StartOver(alice_, alices_chat_);
  const RelayEnvelope envelope = alice_.Send(alices_chat_, bob_, "started over");
  CountedPeerSessions sessions(*bob_.psk);
  sessions.on_load = [&](const int loads) {
    if (loads == kLaterKeyTried) {
      Mark(bob_, bobs_chat_); // after the later epoch's key was picked
    }
  };

  const ThreadReceiveOutcome outcome = BobReceivesOver(sessions, envelope);

  EXPECT_EQ(outcome.decision, IngestDecision::HardReject);
  EXPECT_FALSE(outcome.persisted);
  EXPECT_EQ(EpochOf(bob_, bobs_chat_), 1u);
  EXPECT_FALSE(Holds(bob_, bobs_chat_, "started over"));
  EXPECT_TRUE(IsE2eThreadCompromised(bob_.store, bobs_chat_.id));
}

TEST_F(StartedOverChatTest, BothStartOverAndReadEachOther) {
  Mark(alice_, alices_chat_);
  Mark(bob_, bobs_chat_);
  StartOver(alice_, alices_chat_);
  StartOver(bob_, bobs_chat_);

  ExpectBobReads("from one");
  ExpectAliceReads("from the other");

  EXPECT_EQ(EpochOf(alice_, alices_chat_), 2u);
  EXPECT_EQ(EpochOf(bob_, bobs_chat_), 2u);
}

TEST_F(StartedOverChatTest, TheSideThatStartedOverLessOftenFollows) {
  Mark(alice_, alices_chat_);
  Mark(bob_, bobs_chat_);
  StartOver(alice_, alices_chat_);
  StartOver(alice_, alices_chat_);
  StartOver(bob_, bobs_chat_); // which takes the mark off

  ExpectBobReads("from one");
  ExpectAliceReads("from the other");

  EXPECT_EQ(EpochOf(alice_, alices_chat_), 3u);
  EXPECT_EQ(EpochOf(bob_, bobs_chat_), 3u);
}

TEST_F(StartedOverChatTest, AnEpochIsFollowedUpToTheBound) {
  MoveTo(alice_, alices_chat_, 1 + kMostEpochsFollowed + 1);
  ExpectBobRefuses(alice_.Send(alices_chat_, bob_, "one too far"), kNoLaterKeyTried);
  MoveTo(alice_, alices_chat_, kLastEpoch);
  ExpectBobRefuses(alice_.Send(alices_chat_, bob_, "the last one"), kNoLaterKeyTried);

  MoveTo(alice_, alices_chat_, 1 + kMostEpochsFollowed);
  ExpectBobReads("as far as it goes");
  ExpectAliceReads("an answer");
  EXPECT_EQ(EpochOf(bob_, bobs_chat_), 1 + kMostEpochsFollowed);
}

TEST_F(StartedOverChatTest, TheLastEpochIsFollowedAndNotLeft) {
  MoveTo(bob_, bobs_chat_, kLastEpoch - 1);
  MoveTo(alice_, alices_chat_, kLastEpoch - 1);
  StartOver(alice_, alices_chat_);
  ExpectBobReads("the last one");
  EXPECT_EQ(EpochOf(bob_, bobs_chat_), kLastEpoch);

  EXPECT_FALSE(EpochBumpCoordinator(bob_.store).StartNewSecureChat(bobs_chat_.id));
  EXPECT_FALSE(PskSessionCoordinator(bob_.store, *bob_.psk).RotatePskAndExportBundle(bobs_chat_.id, 1));

  EXPECT_EQ(EpochOf(bob_, bobs_chat_), kLastEpoch);
  ExpectBobReads("still there");
  ExpectAliceReads("an answer");
}

TEST_F(StartedOverChatTest, NoKeyIsTriedOnAnEarlierEpoch) {
  const RelayEnvelope early = alice_.Send(alices_chat_, bob_, "of the first epoch");
  MoveTo(bob_, bobs_chat_, 2);
  ExpectBobRefuses(early, kNoLaterKeyTried);
  MoveTo(bob_, bobs_chat_, kLastEpoch);
  ExpectBobRefuses(early, kNoLaterKeyTried);
}

TEST_F(StartedOverChatTest, AnotherKeyIsTriedOnceAndMovesNothing) {
  // The other side changed the code, and this one has not taken the new one.
  ASSERT_TRUE(PskSessionCoordinator(alice_.store, *alice_.psk).RotatePskAndExportBundle(alices_chat_.id, 1));
  ASSERT_EQ(EpochOf(alice_, alices_chat_), 2u);

  ExpectBobRefuses(alice_.Send(alices_chat_, bob_, "under a new code"), kLaterKeyTried);
}

TEST_F(StartedOverChatTest, ACopyForOneDeviceIsNoPrivateChatsAndMovesNothing) {
  // Private chats have the account's copy alone: one that names our device has no session, so no epoch of ours to pass.
  StartOver(alice_, alices_chat_);
  RelayEnvelope envelope = alice_.Send(alices_chat_, bob_, "for one device");
  ASSERT_EQ(envelope.body.e2e.copies.size(), 1u);
  envelope.body.e2e.copies.front().recipient_device = bob_.keys.device.peer_id;
  alice_.Sign(envelope);

  ExpectBobRefuses(envelope, 1 + kNoLaterKeyTried); // the device's session looked for, then the envelope's key
}

TEST_F(StartedOverChatTest, APublicChatTriesNoKeyOfAnEarlierEpoch) {
  const Thread alices = alice_.DirectThreadTo(bob_);
  const Thread bobs = bob_.DirectThreadTo(alice_);
  ASSERT_TRUE(bob_.ReceiveDirect(alice_.Send(alices, bob_, "public")).persisted);
  // The same key at the next epoch, and nothing with it that opens a session there.
  auto sessions = alice_.psk->List();
  ASSERT_TRUE(sessions);
  for (PeerSessionRecord& session : *sessions) {
    if (session.key.channel == CryptoChannel::E2ePublic) {
      session.session_epoch = 2;
      session.auto_key_init_pending.reset();
      ASSERT_TRUE(alice_.psk->Save(session));
    }
  }

  const ThreadReceiveOutcome outcome = bob_.ReceiveDirect(alice_.Send(alices, bob_, "public, at the next"));

  EXPECT_EQ(outcome.receive_failure, ReceiveFailure::DecryptFailed);
  EXPECT_EQ(EpochOf(bob_, bobs), 1u);
}

/** A private chat cleared or deleted here, once its removed ids are no longer remembered. */
class ClearedPrivateChatTest : public StartedOverChatTest {
protected:
  void SetUp() override {
    StartedOverChatTest::SetUp();
    for (const char* text : {"two", "three"}) {
      seen_.push_back(alice_.Send(alices_chat_, bob_, text));
      ASSERT_TRUE(bob_.ReceiveDirect(seen_.back()).persisted);
    }
  }
  void ClearBobs() { ASSERT_TRUE(bob_.store.ClearMessages(bobs_chat_.id, ClearMessagesOptions{})); }
  void DeleteBobsAndOpenItAgain() {
    ASSERT_TRUE(bob_.store.DeleteThread(bobs_chat_.id));
    bobs_chat_ = bob_.DirectThreadTo(alice_, ThreadChannel::E2e);
  }
  void ExpectNothingSeenComesBack() {
    bob_.store.ForgetRemovedIds();
    for (const RelayEnvelope& envelope : seen_) {
      EXPECT_EQ(bob_.ReceiveDirect(envelope).decision, IngestDecision::BenignDuplicate);
    }
    EXPECT_TRUE(TextsOf(bob_, bobs_chat_).empty());
    EXPECT_FALSE(IsE2eThreadCompromised(bob_.store, bobs_chat_.id));
  }
  void ExpectNothingOfTheEpochLeftComesBack() {
    bob_.store.ForgetRemovedIds();
    const std::vector<std::string> texts = TextsOf(bob_, bobs_chat_);
    for (const RelayEnvelope& envelope : seen_) {
      EXPECT_EQ(bob_.ReceiveDirect(envelope).decision, IngestDecision::HardReject);
    }
    EXPECT_EQ(TextsOf(bob_, bobs_chat_), texts);
    EXPECT_FALSE(IsE2eThreadCompromised(bob_.store, bobs_chat_.id));
  }

  std::vector<RelayEnvelope> seen_;
};

TEST_F(ClearedPrivateChatTest, WhatWasSeenDoesNotComeBackHoweverOftenItIsCleared) {
  for (int n = 0; n < 3; ++n) {
    ClearBobs();
    ExpectNothingSeenComesBack();
  }
  ExpectBobReads("new");
}

TEST_F(ClearedPrivateChatTest, WhatWasSeenDoesNotComeBackInAChatOpenedAgain) {
  DeleteBobsAndOpenItAgain();
  ExpectNothingSeenComesBack();
  DeleteBobsAndOpenItAgain(); // with nothing new in it
  ExpectNothingSeenComesBack();
  ExpectBobReads("new");
}

// A message missing when the chat was cleared comes late, as in a chat that was not: once, and not after a later clear.
TEST_F(ClearedPrivateChatTest, AMessageMissingAtTheClearIsTakenLate) {
  const RelayEnvelope missing = alice_.Send(alices_chat_, bob_, "missing");
  ExpectBobReads("after it");
  ClearBobs();
  ExpectBobReads("new");

  EXPECT_EQ(bob_.ReceiveDirect(missing).decision, IngestDecision::AcceptLateFill);
  EXPECT_TRUE(Holds(bob_, bobs_chat_, "missing"));
  EXPECT_FALSE(bob_.ReceiveDirect(missing).persisted);
  ExpectBobReads("and on");
  EXPECT_EQ(TextsOf(bob_, bobs_chat_).size(), 3u);
  EXPECT_EQ(bob_.store.GetPeerSyncState(bobs_chat_.id, EpochOf(bob_, bobs_chat_)).value().phase, PeerSyncPhase::Ok);

  seen_.push_back(missing);
  ClearBobs();
  ExpectNothingSeenComesBack();
  DeleteBobsAndOpenItAgain();
  ExpectNothingSeenComesBack();
}

TEST_F(ClearedPrivateChatTest, AMessageDeletedAloneBeforeTheClearDoesNotComeBack) {
  ASSERT_TRUE(bob_.store.DeleteMessageContent(bobs_chat_.id, seen_.front().message_id));
  ClearBobs();
  ExpectNothingSeenComesBack();
}

// Nothing is known of what was below a floor the store had before it kept digests: no message is taken there.
TEST_F(ClearedPrivateChatTest, NothingIsTakenBelowAFloorWithoutDigests) {
  const RelayEnvelope missing = alice_.Send(alices_chat_, bob_, "missing");
  const RelayEnvelope next = alice_.Send(alices_chat_, bob_, "next");
  const uint32_t epoch = EpochOf(bob_, bobs_chat_);
  PeerSyncState state = bob_.store.GetPeerSyncState(bobs_chat_.id, epoch).value();
  state.history_floor_seq = missing.sender_seq;
  ASSERT_TRUE(bob_.store.SetPeerSyncState(bobs_chat_.id, epoch, state));
  ClearBobs();
  bob_.store.ForgetRemovedIds();
  for (const RelayEnvelope& envelope : {seen_.front(), missing}) {
    EXPECT_EQ(bob_.ReceiveDirect(envelope).decision, IngestDecision::SilentDiscard);
  }
  EXPECT_TRUE(bob_.ReceiveDirect(next).persisted);
  EXPECT_FALSE(IsE2eThreadCompromised(bob_.store, bobs_chat_.id));
}

TEST_F(ClearedPrivateChatTest, AnEpochStartedOverBeginsWithoutAFloor) {
  ClearBobs();
  StartOver(alice_, alices_chat_);
  ExpectBobReads("first of the new epoch"); // numbered 1, below the floor of the epoch left
  ExpectBobReads("and on");
}

// The floor of an epoch the chat left is let go: what was seen there is refused by its epoch.
TEST_F(ClearedPrivateChatTest, WhatWasSeenInAnEpochLeftDoesNotComeBack) {
  ClearBobs();
  StartOver(alice_, alices_chat_);
  ExpectBobReads("first of the new epoch");
  ExpectNothingOfTheEpochLeftComesBack();
}

// The code as it was first given, pasted again into the chat deleted at a later epoch: the chat stays there.
TEST_F(ClearedPrivateChatTest, TheSameCodeFromAnEarlierEpochLeavesTheChatWhereItIs) {
  const auto first_code = PskSessionCoordinator(alice_.store, *alice_.psk).ExportBundleJson(alices_chat_.id);
  ASSERT_TRUE(first_code);
  StartOver(alice_, alices_chat_);
  ExpectBobReads("first of the new epoch");
  const uint32_t epoch = EpochOf(bob_, bobs_chat_);
  DeleteBobsAndOpenItAgain();
  ASSERT_TRUE(PskSessionCoordinator(bob_.store, *bob_.psk).ImportBundleJson(bobs_chat_.id, *first_code));
  EXPECT_EQ(EpochOf(bob_, bobs_chat_), epoch);
  ExpectNothingOfTheEpochLeftComesBack();
  ExpectBobReads("new");
}

// A new code made at an earlier epoch than the chat's takes it there, as on the side that made it.
TEST_F(ClearedPrivateChatTest, ANewCodeFromAnEarlierEpochIsFollowed) {
  const auto master = GenerateMasterPsk();
  ASSERT_TRUE(master);
  const auto code = PskBundleCodec::SerializeBundle(PskBundleV1{
      .active_epoch = EpochOf(alice_, alices_chat_), .master_psk_b64 = Base64Encode(*master), .retired_epochs = {}});
  ASSERT_TRUE(code);
  const uint32_t epoch = EpochOf(alice_, alices_chat_);
  StartOver(alice_, alices_chat_);
  ExpectBobReads("first of the new epoch");
  ASSERT_GT(EpochOf(bob_, bobs_chat_), epoch);
  DeleteBobsAndOpenItAgain();
  ASSERT_TRUE(PskSessionCoordinator(alice_.store, *alice_.psk).ImportBundleJson(alices_chat_.id, *code));
  ASSERT_TRUE(PskSessionCoordinator(bob_.store, *bob_.psk).ImportBundleJson(bobs_chat_.id, *code));
  EXPECT_EQ(EpochOf(bob_, bobs_chat_), epoch);
  ExpectBobReads("under the new code");
  ExpectBobReads("and on");
}

// A code spelled another way than the codec writes it is no code: the chat stays at the key and the epoch it has.
TEST_F(ClearedPrivateChatTest, TheSameKeySpelledAnotherWayIsRefused) {
  const auto exported = PskSessionCoordinator(alice_.store, *alice_.psk).ExportBundleJson(alices_chat_.id);
  ASSERT_TRUE(exported);
  PskBundleV1 bundle = PskBundleCodec::ParseBundleJson(*exported).value();
  // 32 bytes leave two bits of the last character unused: each other value of them says the same key.
  char& last = bundle.master_psk_b64.at(bundle.master_psk_b64.size() - 2);
  static const std::string kDigits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const size_t digit = kDigits.find(last);
  ASSERT_EQ(digit % 4, 0u);
  StartOver(alice_, alices_chat_);
  ExpectBobReads("first of the new epoch");
  const uint32_t epoch = EpochOf(bob_, bobs_chat_);
  DeleteBobsAndOpenItAgain();
  for (size_t spare = 1; spare < 4; ++spare) {
    last = kDigits[digit + spare];
    EXPECT_FALSE(PskSessionCoordinator(bob_.store, *bob_.psk).ImportRawBase64(bobs_chat_.id, bundle.master_psk_b64));
    const auto spelled = PskBundleCodec::SerializeBundle(bundle);
    EXPECT_FALSE(spelled && PskSessionCoordinator(bob_.store, *bob_.psk).ImportBundleJson(bobs_chat_.id, *spelled));
  }
  EXPECT_EQ(EpochOf(bob_, bobs_chat_), epoch);
  ExpectBobReads("new");
}

/** The peer pastes a code at the epoch it is in and numbers from 1 again, as one that holds nothing of the chat. */
class PeerWithNothingHeldTest : public ClearedPrivateChatTest {
protected:
  void BeginAgain(const std::string& code) {
    for (auto* side : {&alice_, &bob_}) {
      const Thread& chat = side == &alice_ ? alices_chat_ : bobs_chat_;
      ASSERT_TRUE(PskSessionCoordinator(side->store, *side->psk).ImportRawBase64(chat.id, code));
    }
    ASSERT_TRUE(alice_.store.AdoptChatTargetEpoch(alices_chat_.id, EpochOf(alice_, alices_chat_)));
  }
  /** Its first message has the number of another one, removed here: the chat is marked, as one that was not cleared. */
  void ExpectTheChatIsMarked() {
    bob_.store.ForgetRemovedIds();
    EXPECT_EQ(bob_.ReceiveDirect(alice_.Send(alices_chat_, bob_, "from 1 again")).decision,
              IngestDecision::SoftCompromised);
    EXPECT_TRUE(IsE2eThreadCompromised(bob_.store, bobs_chat_.id));
    for (int n = 0; n < 6; ++n) { // past the floor too
      EXPECT_FALSE(bob_.ReceiveDirect(alice_.Send(alices_chat_, bob_, "and on")).persisted) << n;
    }
    EXPECT_TRUE(TextsOf(bob_, bobs_chat_).empty());
  }
};

TEST_F(PeerWithNothingHeldTest, AfterAClearWithTheSameCode) {
  const auto code = PskSessionCoordinator(bob_.store, *bob_.psk).GetExportView(bobs_chat_.id);
  ASSERT_TRUE(code);
  ClearBobs();
  BeginAgain(code->master_psk_b64);
  ExpectTheChatIsMarked();
}

TEST_F(PeerWithNothingHeldTest, AfterAClearWithANewCode) {
  ClearBobs();
  BeginAgain(Base64Encode(GenerateMasterPsk().value()));
  ExpectTheChatIsMarked();
}

TEST_F(PeerWithNothingHeldTest, AfterADeleteWithTheSameCode) {
  const auto code = PskSessionCoordinator(bob_.store, *bob_.psk).GetExportView(bobs_chat_.id);
  ASSERT_TRUE(code);
  DeleteBobsAndOpenItAgain();
  BeginAgain(code->master_psk_b64);
  ExpectTheChatIsMarked();
}

TEST_F(PeerWithNothingHeldTest, AfterADeleteWithANewCode) {
  DeleteBobsAndOpenItAgain();
  BeginAgain(Base64Encode(GenerateMasterPsk().value()));
  ExpectTheChatIsMarked();
}

TEST_F(PeerWithNothingHeldTest, AfterASecondClear) {
  const auto code = PskSessionCoordinator(bob_.store, *bob_.psk).GetExportView(bobs_chat_.id);
  ASSERT_TRUE(code);
  ClearBobs();
  BeginAgain(code->master_psk_b64);
  ExpectTheChatIsMarked();
  ClearBobs();
  BeginAgain(code->master_psk_b64);
  ExpectTheChatIsMarked();
}

/** The first messages of an epoch the peer moved to, when number 1 is not the first that comes. */
class FirstOfAnEpochTest : public StartedOverChatTest {
protected:
  RelayEnvelope Next(const std::string& text) { return alice_.Send(alices_chat_, bob_, text); }
  bool Missing() const {
    return bob_.store.GetPeerSyncState(bobs_chat_.id, EpochOf(bob_, bobs_chat_)).value().phase == PeerSyncPhase::Gap;
  }
};

TEST_F(FirstOfAnEpochTest, TheOnesBeforeTheFirstThatCameAreMissingUntilTheyCome) {
  StartOver(alice_, alices_chat_);
  const RelayEnvelope one = Next("one");
  const RelayEnvelope two = Next("two");
  const ThreadReceiveOutcome first = bob_.ReceiveDirect(Next("three"));
  EXPECT_EQ(first.decision, IngestDecision::AcceptEpochAdvance);
  EXPECT_TRUE(first.opened_gap);
  EXPECT_TRUE(Missing());
  const ThreadReceiveOutcome next = bob_.ReceiveDirect(Next("four"));
  EXPECT_TRUE(next.persisted);
  EXPECT_FALSE(next.opened_gap) << "said once";
  EXPECT_TRUE(bob_.ReceiveDirect(two).persisted);
  EXPECT_TRUE(Missing());
  EXPECT_TRUE(bob_.ReceiveDirect(one).persisted);
  EXPECT_FALSE(Missing());
  for (const char* text : {"one", "two", "three", "four"}) {
    EXPECT_TRUE(Holds(bob_, bobs_chat_, text)) << text;
  }
}

TEST_F(FirstOfAnEpochTest, NothingIsMissingBeforeNumberOne) {
  StartOver(alice_, alices_chat_);
  const ThreadReceiveOutcome first = bob_.ReceiveDirect(Next("one"));
  EXPECT_EQ(first.decision, IngestDecision::AcceptEpochAdvance);
  EXPECT_FALSE(first.opened_gap);
  EXPECT_FALSE(Missing());
}

// One that came in its turn and was refused is not missing; one that never came is.
TEST_F(FirstOfAnEpochTest, WhatCameAndWasRefusedIsNotMissing) {
  StartOver(alice_, alices_chat_);
  const auto refuse = [&](const RelayEnvelope& envelope, const uint32_t epoch) {
    bob_.rows->refuse = true;
    const ThreadReceiveOutcome outcome = bob_.ReceiveDirect(envelope);
    bob_.rows->refuse = false;
    EXPECT_EQ(outcome.decision, IngestDecision::HardReject);
    EXPECT_EQ(EpochOf(bob_, bobs_chat_), epoch) << "a refused message moves no epoch";
  };
  const RelayEnvelope one = Next("one");
  refuse(one, 1);
  refuse(one, 1); // it may come again
  refuse(Next("two"), 1);
  const ThreadReceiveOutcome third = bob_.ReceiveDirect(Next("three"));
  EXPECT_EQ(third.decision, IngestDecision::AcceptEpochAdvance);
  EXPECT_FALSE(third.opened_gap);
  EXPECT_FALSE(Missing());
  ExpectBobReads("four");
  EXPECT_FALSE(Missing());

  StartOver(alice_, alices_chat_);
  const RelayEnvelope first = Next("first");
  const RelayEnvelope second = Next("second");
  refuse(second, 2);
  const ThreadReceiveOutcome next = bob_.ReceiveDirect(Next("third"));
  EXPECT_TRUE(next.persisted);
  EXPECT_TRUE(next.opened_gap) << "the first never came";
  EXPECT_TRUE(bob_.ReceiveDirect(first).persisted);
  EXPECT_TRUE(Missing()) << "the second was not in its turn";
  refuse(second, 3);
  EXPECT_FALSE(Missing());
}

// A refused message of a later epoch, as far as one is followed and at the last there is: the chat goes on where it is.
TEST_F(FirstOfAnEpochTest, ARefusedMessageOfALaterEpochLeavesTheChatAsItWas) {
  const RelayEnvelope one_more = Next("one more");
  const auto before = bob_.store.GetPeerSyncState(bobs_chat_.id, 1).value();
  bob_.rows->refuse = true;
  for (const uint32_t epoch : {1 + kMostEpochsFollowed, kLastEpoch}) {
    SCOPED_TRACE(epoch);
    MoveTo(alice_, alices_chat_, epoch);
    const ThreadReceiveOutcome outcome = bob_.ReceiveDirect(Next("refused"));
    EXPECT_EQ(outcome.decision, IngestDecision::HardReject);
    EXPECT_EQ(EpochOf(bob_, bobs_chat_), 1u);
    const auto kept = bob_.store.GetPeerSyncState(bobs_chat_.id, epoch).valueOr(PeerSyncState{});
    EXPECT_EQ(kept.contiguous_peer_seq, epoch == kLastEpoch ? 0u : 1u) << "past the bound no copy is read";
  }
  bob_.rows->refuse = false;

  const ThreadReceiveOutcome next = bob_.ReceiveDirect(one_more);
  EXPECT_EQ(next.decision, IngestDecision::AcceptContiguous);
  EXPECT_TRUE(next.persisted);
  const auto after = bob_.store.GetPeerSyncState(bobs_chat_.id, 1).value();
  EXPECT_EQ(after.contiguous_peer_seq, before.contiguous_peer_seq + 1);
  EXPECT_EQ(after.phase, PeerSyncPhase::Ok);
  const RelayEnvelope answer = bob_.Send(bobs_chat_, alice_, "an answer");
  EXPECT_EQ(answer.session_epoch, 1u);
  EXPECT_EQ(answer.sender_seq, 2u) << "and its own numbers go on";
}

TEST_F(FirstOfAnEpochTest, ThePersonEndsIt) {
  StartOver(alice_, alices_chat_);
  const RelayEnvelope one = Next("one");
  ASSERT_TRUE(bob_.ReceiveDirect(Next("two")).persisted);
  const uint32_t epoch = EpochOf(bob_, bobs_chat_);
  ASSERT_TRUE(bob_.threads->Timeline().EndGap(bobs_chat_.id, epoch));
  EXPECT_FALSE(Missing());
  ExpectBobReads("three");
  EXPECT_FALSE(Missing());
  EXPECT_TRUE(bob_.ReceiveDirect(one).persisted) << "late, and taken";
  EXPECT_FALSE(Missing());
}

TEST_F(FirstOfAnEpochTest, NothingIsSaidOnTheSideThatStartedOver) {
  StartOver(bob_, bobs_chat_);
  ExpectAliceReads("over");
  (void)Next("one");
  const ThreadReceiveOutcome first = bob_.ReceiveDirect(Next("two"));
  EXPECT_TRUE(first.persisted);
  EXPECT_FALSE(first.opened_gap);
  EXPECT_FALSE(Missing());
}

TEST_F(FirstOfAnEpochTest, AClearEndsItAndTheFirstIsStillTakenLate) {
  StartOver(alice_, alices_chat_);
  const RelayEnvelope one = Next("one");
  ASSERT_TRUE(bob_.ReceiveDirect(Next("two")).persisted);
  ASSERT_TRUE(bob_.store.ClearMessages(bobs_chat_.id, ClearMessagesOptions{}));
  EXPECT_FALSE(Missing());
  ExpectBobReads("three");
  EXPECT_FALSE(Missing());
  EXPECT_TRUE(bob_.ReceiveDirect(one).persisted);
  EXPECT_FALSE(Missing());
}

} // namespace
} // namespace pp::conversation
