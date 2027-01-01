// The receive pipeline's timeline step on its own (ThreadTimelineIngest), over the store in memory: a copy stored
// moves its numbering's tail and another message at its seq is dropped, a refused message's seq is consumed, a newer
// app's seq is closed, a group copy's numbering starts from scratch, a copy the store failed to keep is taken when it
// comes again; and the tail's rule (AdvanceContiguous). The pipeline's paths through it run in messaging's tests
// (e2e_relay_crypto, group_invite_ingest, concurrent_receive and the rest).
#include "conversation/ThreadTimelineIngest.h"
#include "conversation/testing/InMemoryConversationStore.h"

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <utility>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {
namespace {

constexpr char kPeer[] = "account:peer";

/** The store in memory, but the write of a new row `fail_id` fails once (the disk refused it). */
class FailingAppendStore : public InMemoryConversationStore {
public:
  std::string fail_id;

  Roe<ThreadMessage> AppendMessage(const ThreadMessage& message) override {
    if (!fail_id.empty() && message.id == fail_id) {
      fail_id.clear();
      return Error("append failed");
    }
    return InMemoryConversationStore::AppendMessage(message);
  }
  Roe<ThreadMessage> InsertMessageBefore(const ThreadMessage& message, const std::string& next_id) override {
    if (!fail_id.empty() && message.id == fail_id) {
      fail_id.clear();
      return Error("insert failed");
    }
    return InMemoryConversationStore::InsertMessageBefore(message, next_id);
  }
};

class ThreadTimelineIngestTest : public ::testing::Test {
protected:
  void SetUp() override {
    DirectChatTarget target{
        .peer_identity_kind = "account", .peer_identity_value = kPeer, .channel = ThreadChannel::E2ePublic};
    auto thread = store_.FindOrCreateDirectThread(target, kPeer, "Peer");
    ASSERT_TRUE(thread);
    thread_id_ = thread->id;
  }

  TimelineCopy Copy(const uint64_t seq) const {
    return {.thread_id = thread_id_,
            .session_epoch = 1,
            .sender_seq = seq,
            .message_id = "m" + std::to_string(seq),
            .sender = kPeer,
            .seq_owner = kPeer,
            .numbering = ""};
  }

  static ThreadMessage Row(const TimelineCopy& copy) {
    ThreadMessage row;
    row.id = copy.message_id;
    row.thread_id = copy.thread_id;
    row.sender_contact_id = copy.seq_owner;
    row.sender_device = copy.numbering.empty() ? std::nullopt : std::optional(copy.numbering);
    row.content_type = ChatContentType::Text;
    row.text = "hello";
    row.sender_seq = copy.sender_seq;
    row.session_epoch = copy.session_epoch;
    row.timestamp = static_cast<int64_t>(copy.sender_seq);
    row.received_at = 1'000'000'000;
    row.delivery = MessageDelivery::Relayed;
    row.relay_visible = true;
    return row;
  }

  IngestClassifierResult Classify(const TimelineCopy& copy, const bool strict = false) {
    auto start = timeline_.DirectSyncState(copy, false, false, std::nullopt);
    EXPECT_TRUE(start);
    return timeline_.Classify(copy, start ? start->sync_state : PeerSyncState{}, 1, strict, false);
  }

  /** A private chat's copy at `seq` classified and committed; whether it was stored. */
  bool TakePrivate(const uint64_t seq) {
    const TimelineCopy copy = Copy(seq);
    const IngestClassifierResult classified = Classify(copy, /*strict=*/true);
    EXPECT_TRUE(classified.persist_message) << "seq " << seq << ": " << classified.reason;
    return classified.persist_message && timeline_.Commit(copy, Row(copy), classified, std::nullopt) != Filed::No;
  }

  PeerSyncState State() const { return store_.GetPeerSyncState(thread_id_, 1).value(); }

  /** Where `copy`, written at `sent`, is filed when it comes here at `got_`. */
  Filed File(const TimelineCopy& copy, const int64_t sent) {
    ThreadMessage row = Row(copy);
    row.timestamp = sent;
    row.received_at = got_;
    return timeline_.Commit(copy, row, Classify(copy), std::nullopt);
  }
  /** A copy a device of the peer numbered itself. */
  TimelineCopy Of(const std::string& device, const uint64_t seq) const {
    TimelineCopy copy = Copy(seq);
    copy.message_id = device + std::to_string(seq);
    copy.numbering = device;
    return copy;
  }
  std::vector<std::string> Order() const {
    std::vector<std::string> ids;
    const auto rows = store_.GetMessages(thread_id_).value();
    for (const ThreadMessage& row : rows) {
      ids.push_back(row.id);
    }
    return ids;
  }

  int64_t got_ = 1'000'000'000;
  FailingAppendStore store_;
  ThreadTimelineIngest timeline_{store_};
  std::string thread_id_;
};

TEST_F(ThreadTimelineIngestTest, AStoredCopyMovesTheTailAndAnotherMessageAtItsSeqIsDropped) {
  const TimelineCopy first = Copy(1);
  const IngestClassifierResult classified = Classify(first);
  ASSERT_TRUE(classified.persist_message);
  ASSERT_EQ(timeline_.Commit(first, Row(first), classified, std::nullopt), Filed::Newest);
  EXPECT_EQ(State().contiguous_peer_seq, 1u);

  TimelineCopy rewound = Copy(1);
  rewound.message_id = "another";
  const IngestClassifierResult again = Classify(rewound);
  EXPECT_FALSE(again.persist_message);
  EXPECT_EQ(again.decision, IngestDecision::SilentDiscard) << "the first seen keeps its seq";
}

TEST_F(ThreadTimelineIngestTest, ARefusedMessagesSeqIsConsumed) {
  const TimelineCopy refused = Copy(1);
  const IngestClassifierResult classified = Classify(refused);
  timeline_.ConsumeRefusedSeq(refused, classified);
  EXPECT_EQ(State().empty_closed_seqs, (std::vector<uint64_t>{1}));
  EXPECT_TRUE(store_.GetMessages(thread_id_).value().empty()) << "nothing is stored for it";
}

TEST_F(ThreadTimelineIngestTest, ANewerAppsSeqIsClosedAndTheTailMovesThroughIt) {
  const TimelineCopy first = Copy(1);
  ASSERT_EQ(timeline_.Commit(first, Row(first), Classify(first), std::nullopt), Filed::Newest);
  timeline_.CloseNewerSeq(Copy(2));
  EXPECT_EQ(State().contiguous_peer_seq, 2u);
  EXPECT_EQ(State().empty_closed_seqs, (std::vector<uint64_t>{2}));

  timeline_.CloseNewerSeq(Copy(1)); // a row holds seq 1: nothing changes
  EXPECT_EQ(State().empty_closed_seqs, (std::vector<uint64_t>{2}));
}

TEST_F(ThreadTimelineIngestTest, AGroupCopysNumberingStartsFromScratch) {
  TimelineCopy copy = Copy(5);
  copy.numbering = "device-a";
  const PeerSyncState state = timeline_.GroupSyncState(copy);
  EXPECT_EQ(state.contiguous_peer_seq, 0u);
  EXPECT_EQ(state.loaded_max_seq, 0u);
}

// A copy the store failed to keep is not in the replay window either: when it comes again (a resend, the relay, a
// repair) it is taken, not refused as a replay — in a private chat that would mark the chat compromised.
TEST_F(ThreadTimelineIngestTest, ACopyTheStoreFailedToKeepIsTakenWhenItComesAgain) {
  ASSERT_TRUE(TakePrivate(1));
  store_.fail_id = "m3";
  EXPECT_FALSE(TakePrivate(3)) << "a gap the store did not keep";
  const IngestClassifierResult again = Classify(Copy(3), /*strict=*/true);
  EXPECT_EQ(again.decision, IngestDecision::AcceptGap) << again.reason;
  EXPECT_TRUE(again.persist_message);
}

// Nor does the tail move over it: the next seq is a gap until the failed one comes again.
TEST_F(ThreadTimelineIngestTest, TheTailDoesNotMoveOverACopyTheStoreFailedToKeep) {
  ASSERT_TRUE(TakePrivate(1));
  store_.fail_id = "m2";
  EXPECT_FALSE(TakePrivate(2));
  ASSERT_TRUE(TakePrivate(3));
  EXPECT_EQ(State().contiguous_peer_seq, 1u) << "seq 2 is not stored";
  EXPECT_EQ(State().phase, PeerSyncPhase::Gap);
  ASSERT_TRUE(TakePrivate(2)); // it comes again
  EXPECT_EQ(State().contiguous_peer_seq, 3u);
  EXPECT_EQ(State().phase, PeerSyncPhase::Ok);
}

// pp-specs programs/outside-time, § 5 (3).
TEST_F(ThreadTimelineIngestTest, AMessageThatWasMissedGoesToItsNumbersPlace) {
  ASSERT_EQ(File(Copy(1), 100), Filed::Newest);
  ASSERT_EQ(File(Copy(4), 400), Filed::Newest);
  EXPECT_EQ(File(Copy(3), 300), Filed::InPlace);
  EXPECT_EQ(File(Copy(2), 300), Filed::InPlace) << "written at the same time as the one after it";
  EXPECT_EQ(File(Copy(5), 50), Filed::Newest) << "nothing after it is held, whatever its time says";
  EXPECT_EQ(Order(), (std::vector<std::string>{"m1", "m2", "m3", "m4", "m5"}));
  EXPECT_EQ(State().contiguous_peer_seq, 5u);
}

// A device that began its numbering again writes new messages under numbers lower than ones held.
TEST_F(ThreadTimelineIngestTest, AMessageWrittenAfterTheOneNumberedHigherIsTheNewest) {
  ASSERT_EQ(File(Copy(1), 100), Filed::Newest);
  ASSERT_EQ(File(Copy(5), 500), Filed::Newest);
  EXPECT_EQ(File(Copy(2), 501), Filed::Newest);
  EXPECT_EQ(Order(), (std::vector<std::string>{"m1", "m5", "m2"}));
}

TEST_F(ThreadTimelineIngestTest, APlaceIsAmongTheMessagesOfItsOwnNumbering) {
  ASSERT_EQ(File(Of("phone", 3), 300), Filed::Newest);
  ASSERT_EQ(File(Of("mac", 1), 100), Filed::Newest);
  ASSERT_EQ(File(Of("mac", 3), 300), Filed::Newest);
  ASSERT_EQ(File(Of("phone", 4), 400), Filed::Newest);
  EXPECT_EQ(File(Of("mac", 2), 200), Filed::InPlace);
  EXPECT_EQ(Order(), (std::vector<std::string>{"phone3", "mac1", "mac2", "mac3", "phone4"}));
}

TEST_F(ThreadTimelineIngestTest, APlaceTheStoreFailedToWriteIsTakenWhenTheCopyComesAgain) {
  ASSERT_TRUE(TakePrivate(1));
  ASSERT_TRUE(TakePrivate(3));
  store_.fail_id = "m2";
  EXPECT_FALSE(TakePrivate(2));
  EXPECT_EQ(State().contiguous_peer_seq, 1u);
  ASSERT_TRUE(TakePrivate(2));
  EXPECT_EQ(Order(), (std::vector<std::string>{"m1", "m2", "m3"}));
  EXPECT_EQ(State().contiguous_peer_seq, 3u);
}

// A place is only among messages that came about when this one did, by our clock: whether the number is a gap's or one
// below the first this device held of the numbering.
TEST_F(ThreadTimelineIngestTest, AMessageThatComesLaterIsTheNewestWhateverItsNumberAndTimeSay) {
  ASSERT_EQ(File(Of("phone", 50), 500), Filed::Newest);
  ASSERT_EQ(File(Of("phone", 52), 520), Filed::Newest);
  got_ += ThreadTimelineIngest::kFillMs;
  EXPECT_EQ(File(Of("phone", 51), 510), Filed::InPlace);
  EXPECT_EQ(File(Of("phone", 40), 400), Filed::InPlace);
  got_ += 1;
  EXPECT_EQ(File(Of("phone", 49), 490), Filed::Newest) << "phone50 came longer ago";
  EXPECT_EQ(File(Of("phone", 20), 200), Filed::Newest);
  EXPECT_EQ(Order(), (std::vector<std::string>{"phone40", "phone50", "phone51", "phone52", "phone49", "phone20"}));
}

// Every row the place would move counts, not the next number's alone: no run of messages keeps an old place open.
TEST_F(ThreadTimelineIngestTest, APlaceDoesNotStayOpenThroughTheMessagesPutThere) {
  ASSERT_EQ(File(Of("phone", 50), 500), Filed::Newest);
  got_ += ThreadTimelineIngest::kFillMs;
  ASSERT_EQ(File(Of("phone", 49), 490), Filed::InPlace);
  got_ += ThreadTimelineIngest::kFillMs;
  EXPECT_EQ(File(Of("phone", 48), 480), Filed::Newest) << "phone49 just came, phone50 did not";
}

TEST_F(ThreadTimelineIngestTest, OurOwnRowsAfterTheGapCountByTheirTime) {
  const auto ours = [&](const std::string& id, const int64_t at) {
    ThreadMessage row;
    row.id = id;
    row.thread_id = thread_id_;
    row.sender_contact_id = kLocalSelfContactId;
    row.text = "ours";
    row.timestamp = at;
    ASSERT_TRUE(store_.AppendMessage(row));
  };
  ASSERT_EQ(File(Copy(3), 300), Filed::Newest);
  ours("o1", got_ + 1);
  EXPECT_EQ(File(Copy(2), 200), Filed::InPlace);
  ours("o2", got_ - ThreadTimelineIngest::kFillMs - 1);
  EXPECT_EQ(File(Copy(1), 100), Filed::Newest);
}

// A peer's row kept from before its time of receipt was: when it came is not known, and its sender's word is no answer.
TEST_F(ThreadTimelineIngestTest, ARowWithNoTimeOfReceiptIsOld) {
  const int64_t now = std::exchange(got_, 0);
  ASSERT_EQ(File(Copy(2), now), Filed::Newest);
  got_ = now;
  EXPECT_EQ(File(Copy(1), 100), Filed::Newest);
}

TEST_F(ThreadTimelineIngestTest, APlaceMovesABoundedNumberOfRows) {
  ASSERT_EQ(File(Of("phone", 5), 500), Filed::Newest);
  for (uint64_t n = 1; n < ThreadTimelineIngest::kMostRowsMoved - 1; ++n) {
    ASSERT_EQ(File(Of("mac", n), 600), Filed::Newest);
  }
  EXPECT_EQ(File(Of("phone", 4), 400), Filed::InPlace);
  ASSERT_EQ(File(Of("tablet", 1), 700), Filed::Newest);
  EXPECT_EQ(File(Of("phone", 3), 300), Filed::Newest);
}

// Older history this device asked for goes before what it holds, however long ago that came.
TEST_F(ThreadTimelineIngestTest, HistoryAskedForGoesToItsPlace) {
  ASSERT_EQ(File(Copy(5), 500), Filed::Newest);
  got_ += 7 * 24 * 60 * 60 * 1000;
  for (const uint64_t seq : {3u, 2u}) {
    const TimelineCopy copy = Copy(seq);
    ThreadMessage row = Row(copy);
    row.received_at = got_;
    const IngestClassifierResult classified = timeline_.Classify(copy, State(), 1, /*strict=*/true, true);
    ASSERT_TRUE(classified.asked_for);
    EXPECT_EQ(timeline_.Commit(copy, row, classified, std::nullopt), Filed::InPlace);
  }
  EXPECT_FALSE(timeline_.Classify(Copy(4), State(), 1, /*strict=*/false, true).asked_for) << "not below what is held";
  EXPECT_EQ(Order(), (std::vector<std::string>{"m2", "m3", "m5"}));
}

// A gap held over a restart (the replay windows are gone, the rows are not): it lasts until its last missing message,
// and the tail then goes on through what was stored past it.
TEST_F(ThreadTimelineIngestTest, AGapHeldOverARestartEndsWithItsLastMissingMessage) {
  ASSERT_TRUE(TakePrivate(1));
  ASSERT_TRUE(TakePrivate(4));
  ASSERT_TRUE(TakePrivate(5));
  ASSERT_EQ(State().phase, PeerSyncPhase::Gap);
  ThreadTimelineIngest restarted{store_};
  const auto take = [&](const uint64_t seq) {
    const TimelineCopy copy = Copy(seq);
    const auto start = restarted.DirectSyncState(copy, false, false, std::nullopt);
    const IngestClassifierResult classified =
        restarted.Classify(copy, start ? start->sync_state : PeerSyncState{}, 1, /*strict=*/true, false);
    return classified.persist_message && restarted.Commit(copy, Row(copy), classified, std::nullopt) != Filed::No;
  };
  ASSERT_TRUE(take(2));
  EXPECT_EQ(State().phase, PeerSyncPhase::Gap) << "3 is still missing";
  EXPECT_EQ(State().contiguous_peer_seq, 2u);
  ASSERT_TRUE(take(3));
  EXPECT_EQ(State().phase, PeerSyncPhase::Ok);
  EXPECT_EQ(State().contiguous_peer_seq, 5u);
  ASSERT_TRUE(take(6));
  EXPECT_EQ(State().contiguous_peer_seq, 6u);
}

TEST(ThreadTimelineTest, TheTailMovesThroughStoredSeqsAndStopsAtTheFirstMissing) {
  PeerSyncState state;
  state.phase = PeerSyncPhase::Gap;
  state.contiguous_peer_seq = 5;
  state.loaded_max_seq = 9;
  const std::set<uint64_t> stored{6, 7, 9};
  EXPECT_TRUE(thread_timeline::AdvanceContiguous(state, [&](uint64_t seq) { return stored.count(seq) > 0; }));
  EXPECT_EQ(state.contiguous_peer_seq, 7u) << "stops at the first missing";
  EXPECT_EQ(state.phase, PeerSyncPhase::Gap);
  EXPECT_FALSE(thread_timeline::AdvanceContiguous(state, [&](uint64_t seq) { return stored.count(seq) > 0; }));
  EXPECT_TRUE(thread_timeline::AdvanceContiguous(state, [](uint64_t) { return true; }));
  EXPECT_EQ(state.contiguous_peer_seq, 9u);
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
}

// A refused message's seq, closed as empty, does not stop the tail when the gap before it fills.
TEST(ThreadTimelineTest, TheTailPassesASeqClosedAsEmpty) {
  PeerSyncState state = DefaultPeerSyncState();
  state.contiguous_peer_seq = 3;
  state.loaded_max_seq = 6;
  state.phase = PeerSyncPhase::Gap;
  state.empty_closed_seqs = {5};
  const std::set<uint64_t> stored = {4, 6};
  EXPECT_TRUE(thread_timeline::AdvanceContiguous(state, [&](uint64_t seq) { return stored.count(seq) > 0; }));
  EXPECT_EQ(state.contiguous_peer_seq, 6u);
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);
}

} // namespace
} // namespace pp::conversation
