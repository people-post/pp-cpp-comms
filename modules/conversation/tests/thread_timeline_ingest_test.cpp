// The receive pipeline's timeline step on its own (ThreadTimelineIngest), over the store in memory: a copy stored
// moves its numbering's tail and another message at its seq is dropped, a refused message's seq is consumed, a newer
// app's seq is closed, a group copy's numbering starts from scratch, a copy the store failed to keep is taken when it
// comes again; a private chat's numbers (one run, whose rows say what is held); and the tail's rule
// (AdvanceContiguous). The pipeline's paths through it run in messaging's tests (e2e_relay_crypto, group_invite_ingest,
// concurrent_receive and the rest).
#include "conversation/ThreadTimelineIngest.h"
#include "conversation/testing/InMemoryConversationStore.h"
#include "delivery/types/MessagingLimits.h"

#include <gtest/gtest.h>
#include <initializer_list>
#include <limits>
#include <ostream>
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

  /** Copy, of a private chat. */
  TimelineCopy Private(const uint64_t seq) const {
    TimelineCopy copy = Copy(seq);
    copy.private_chat = true;
    return copy;
  }

  IngestClassifierResult Classify(const TimelineCopy& copy, const bool asked_older = false) {
    auto start = timeline_.DirectSyncState(copy, false, false, std::nullopt);
    EXPECT_TRUE(start);
    return timeline_.Classify(copy, start ? start->sync_state : PeerSyncState{}, 1, asked_older);
  }

  /** A private chat's copy at `seq` classified and committed; whether it was stored. */
  bool TakePrivate(const uint64_t seq) {
    const TimelineCopy copy = Private(seq);
    const IngestClassifierResult classified = Classify(copy);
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
    const TimelineCopy copy = Private(seq);
    ThreadMessage row = Row(copy);
    row.received_at = got_;
    const IngestClassifierResult classified = Classify(copy, /*asked_older=*/true);
    ASSERT_TRUE(classified.asked_for);
    EXPECT_EQ(timeline_.Commit(copy, row, classified, std::nullopt), Filed::InPlace);
  }
  EXPECT_FALSE(Classify(Copy(4), /*asked_older=*/true).asked_for) << "not below what is held";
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
    const TimelineCopy copy = Private(seq);
    const auto start = restarted.DirectSyncState(copy, false, false, std::nullopt);
    const IngestClassifierResult classified =
        restarted.Classify(copy, start ? start->sync_state : PeerSyncState{}, 1, false);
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

/** A private chat's numbers: the state after each message, read from the store it was written to. */
class PrivateNumbersTest : public ThreadTimelineIngestTest {
protected:
  struct At {
    uint64_t run = 0;
    uint64_t oldest = 0;
    uint64_t newest = 0;
    PeerSyncPhase phase = PeerSyncPhase::Ok;
    bool operator==(const At&) const = default;
    friend std::ostream& operator<<(std::ostream& out, const At& at) {
      return out << "{run " << at.run << ", oldest " << at.oldest << ", newest " << at.newest << ", phase "
                 << static_cast<int>(at.phase) << "}";
    }
  };
  At Now() const {
    const PeerSyncState state = State();
    EXPECT_TRUE(state.empty_closed_seqs.empty()) << "no list of closed numbers is kept";
    return {state.contiguous_peer_seq, state.loaded_min_seq, state.loaded_max_seq, state.phase};
  }
  void Take(std::initializer_list<uint64_t> seqs) {
    for (const uint64_t seq : seqs) {
      ASSERT_TRUE(TakePrivate(seq)) << seq;
    }
  }
  void Refuse(const uint64_t seq) { timeline_.ConsumeRefusedSeq(Private(seq), Classify(Private(seq))); }
  void Clear(const uint64_t floor) {
    PeerSyncState state;
    state.history_floor_seq = floor;
    ASSERT_TRUE(store_.SetPeerSyncState(thread_id_, 1, state));
  }
  static constexpr PeerSyncPhase kOk = PeerSyncPhase::Ok;
  static constexpr PeerSyncPhase kGap = PeerSyncPhase::Gap;
};

TEST_F(PrivateNumbersTest, FarAheadIsKeptAndLeavesAGap) {
  Take({1, 2});
  Take({1000});
  EXPECT_EQ(Now(), (At{2, 1, 1000, kGap}));
  Take({1001, kMaxSenderSeq});
  EXPECT_EQ(Now(), (At{2, 1, kMaxSenderSeq, kGap}));
}

TEST_F(PrivateNumbersTest, AGapEndsWithItsLastMissingMessageInAnyOrder) {
  Take({1, 5, 3, 2});
  EXPECT_EQ(Now(), (At{3, 1, 5, kGap}));
  Take({4});
  EXPECT_EQ(Now(), (At{5, 1, 5, kOk}));
}

// Which messages say for the first time that others are missing.
TEST_F(PrivateNumbersTest, OnlyWhatWasNotKnownToBeMissingOpensAGap) {
  const struct {
    const char* what;
    std::vector<uint64_t> held;
    uint64_t floor;
    uint64_t seq;
    bool opens;
  } rows[] = {
      {"the first of a chat", {}, 0, 9, false},
      {"the next", {1, 2}, 0, 3, false},
      {"one further ahead", {1, 2}, 0, 4, true},
      {"the next after the newest, with others missing", {1, 4}, 0, 5, false},
      {"further ahead again", {1, 4}, 0, 6, true},
      {"one of those missing", {1, 9}, 0, 5, false},
      {"the last one missing", {1, 3}, 0, 2, false},
      {"before the oldest, next to it", {5}, 0, 4, false},
      {"before the oldest, with one between", {5}, 0, 3, true},
      {"the next after what was cleared", {}, 4, 5, false},
      {"one further after what was cleared", {}, 4, 6, true},
      {"at what was cleared", {}, 4, 4, false},
      {"one held already", {1, 4}, 0, 4, false},
      {"the highest number there is", {1}, 0, kMaxSenderSeq, true},
      {"one above it", {1}, 0, kMaxSenderSeq + 1, false},
      {"no number", {1}, 0, 0, false},
  };
  ReplayWindow window;
  for (const auto& row : rows) {
    SCOPED_TRACE(row.what);
    PeerSyncState state;
    state.history_floor_seq = row.floor;
    for (const uint64_t seq : row.held) {
      IngestClassifierInput input;
      input.sender_seq = seq;
      input.sync_state = state;
      state = E2eIngestClassifier::Classify(input, window).sync_state;
    }
    IngestClassifierInput input;
    input.sender_seq = row.seq;
    input.sync_state = state;
    input.has_message_id = std::find(row.held.begin(), row.held.end(), row.seq) != row.held.end();
    EXPECT_EQ(E2eIngestClassifier::Classify(input, window).opens_gap, row.opens);
  }
}

TEST_F(PrivateNumbersTest, TheRunMovesThroughMoreRowsThanAPage) {
  Take({1});
  for (uint64_t seq = 3; seq <= 253; ++seq) {
    Take({seq});
  }
  EXPECT_EQ(Now(), (At{1, 1, 253, kGap}));
  Take({2});
  EXPECT_EQ(Now(), (At{253, 1, 253, kOk}));
}

TEST_F(PrivateNumbersTest, AFirstMessageStartsTheRunAndTheOneBeforeItJoins) {
  Take({2, 1});
  EXPECT_EQ(Now(), (At{2, 1, 2, kOk}));
}

TEST_F(PrivateNumbersTest, TheOneBeforeTheOldestOpensNoGapThatWasEnded) {
  Take({5, 8});
  ASSERT_TRUE(timeline_.EndGap(thread_id_, 1));
  Take({4});
  EXPECT_EQ(Now(), (At{8, 4, 8, kOk})) << "6 and 7 are not missing again";
}

TEST_F(PrivateNumbersTest, AnEarlierOneThatDoesNotJoinLeavesAGapUpToTheOldest) {
  Take({10, 11});
  Take({7});
  EXPECT_EQ(Now(), (At{7, 7, 11, kGap}));
  Take({9, 8});
  EXPECT_EQ(Now(), (At{11, 7, 11, kOk}));
}

TEST_F(PrivateNumbersTest, OlderHistoryAskedForLeavesNoGap) {
  Take({10});
  const TimelineCopy copy = Private(7);
  const IngestClassifierResult classified = Classify(copy, /*asked_older=*/true);
  EXPECT_TRUE(classified.asked_for);
  ASSERT_NE(timeline_.Commit(copy, Row(copy), classified, std::nullopt), Filed::No);
  EXPECT_EQ(Now(), (At{10, 7, 10, kOk}));
}

TEST_F(PrivateNumbersTest, OnlyAnotherMessageAtANumberMarksTheChat) {
  Take({1, 2});
  EXPECT_EQ(Classify(Private(2)).decision, IngestDecision::BenignDuplicate);
  TimelineCopy other = Private(2);
  other.message_id = "another";
  const IngestClassifierResult classified = Classify(other);
  EXPECT_EQ(classified.decision, IngestDecision::SoftCompromised);
  timeline_.LatchCompromised(other, classified);
  EXPECT_EQ(Classify(Private(3)).decision, IngestDecision::SoftCompromised);
  ASSERT_TRUE(timeline_.EndGap(thread_id_, 1));
  EXPECT_EQ(State().phase, PeerSyncPhase::Compromised) << "a mark is not a gap to end";
  EXPECT_FALSE(timeline_.CloseBetween(thread_id_, 1, kPeer, 2, 9).value());
}

TEST_F(PrivateNumbersTest, ANumberOutOfRangeIsRefusedAndChangesNothing) {
  Take({1});
  const At before = Now();
  for (const uint64_t seq : {uint64_t{0}, kMaxSenderSeq + 1, std::numeric_limits<uint64_t>::max()}) {
    for (const bool private_chat : {true, false}) {
      TimelineCopy copy = Copy(seq);
      copy.message_id = "out-of-range";
      copy.private_chat = private_chat;
      const IngestClassifierResult classified = Classify(copy);
      EXPECT_EQ(classified.decision, IngestDecision::HardReject) << seq;
      EXPECT_FALSE(classified.persist_message);
      timeline_.CloseNewerSeq(copy);
      EXPECT_EQ(Now(), before) << seq;
    }
  }
}

TEST_F(PrivateNumbersTest, TheHighestNumberIsTakenFirstAndLast) {
  Take({kMaxSenderSeq});
  EXPECT_EQ(Now(), (At{kMaxSenderSeq, kMaxSenderSeq, kMaxSenderSeq, kOk}));
}

TEST_F(PrivateNumbersTest, AfterAClearTheRunBeginsAtTheFloor) {
  Clear(4);
  EXPECT_EQ(Classify(Private(4)).decision, IngestDecision::SilentDiscard);
  Take({7});
  EXPECT_EQ(Now(), (At{4, 7, 7, kGap})) << "5 and 6 are missing";
  Take({5});
  EXPECT_EQ(Now(), (At{5, 5, 7, kGap}));
  Take({6});
  EXPECT_EQ(Now(), (At{7, 5, 7, kOk}));
}

TEST_F(PrivateNumbersTest, TheNextAfterTheFloorLeavesNoGap) {
  Clear(4);
  Take({5});
  EXPECT_EQ(Now(), (At{5, 5, 5, kOk}));
}

TEST_F(PrivateNumbersTest, ARefusedMessageIsPassedInItsTurn) {
  Take({1});
  Refuse(2);
  EXPECT_EQ(Now(), (At{2, 1, 2, kOk}));
  Take({3});
  Refuse(5);
  EXPECT_EQ(Now(), (At{3, 1, 5, kGap})) << "4 may still come, and 5 is asked for with it";
  Take({4});
  Refuse(5);
  EXPECT_EQ(Now(), (At{5, 1, 5, kOk}));
  Refuse(2);
  EXPECT_EQ(Now(), (At{5, 1, 5, kOk})) << "the run is past it";
}

TEST_F(PrivateNumbersTest, ARefusedMessageFromBeforeTheOldestTakesTheRunNowhere) {
  Take({10});
  Refuse(5);
  EXPECT_EQ(Now(), (At{10, 10, 10, kOk}));
}

// Nothing vouches for the number of a newer app's copy: it is passed as the very next one only.
TEST_F(PrivateNumbersTest, ANewerAppsNumberIsPassedInItsTurnOnly) {
  const uint64_t any[] = {0, 1, 2, 3, 9, kMaxSenderSeq, std::numeric_limits<uint64_t>::max()};
  for (const uint64_t seq : any) {
    timeline_.CloseNewerSeq(Private(seq));
    EXPECT_EQ(Now(), (At{0, 0, 0, kOk})) << seq << " is no start";
  }
  Take({1});
  for (const uint64_t seq : any) {
    if (seq != 2) {
      timeline_.CloseNewerSeq(Private(seq));
      EXPECT_EQ(Now(), (At{1, 1, 1, kOk})) << seq;
    }
  }
  timeline_.CloseNewerSeq(Private(2));
  EXPECT_EQ(Now(), (At{2, 1, 2, kOk}));
  Take({4});
  timeline_.CloseNewerSeq(Private(3));
  EXPECT_EQ(Now(), (At{4, 1, 4, kOk})) << "and on through what is held";
}

// The chat followed the peer to an epoch on its number 3: the first two are missing, and either may be a newer app's.
TEST_F(PrivateNumbersTest, ANewerAppsNumberAtTheStartOfAnEpochThatBeganPastOne) {
  Take({3});
  PeerSyncState state = State();
  state.contiguous_peer_seq = 0;
  state.phase = kGap;
  ASSERT_TRUE(store_.SetPeerSyncState(thread_id_, 1, state));
  timeline_.CloseNewerSeq(Private(2));
  EXPECT_EQ(Now(), (At{0, 3, 3, kGap})) << "not its turn";
  timeline_.CloseNewerSeq(Private(1));
  EXPECT_EQ(Now(), (At{1, 3, 3, kGap}));
  timeline_.CloseNewerSeq(Private(2));
  EXPECT_EQ(Now(), (At{3, 3, 3, kOk}));
}

TEST_F(PrivateNumbersTest, ANewerAppsNumberAfterAClear) {
  Clear(4);
  for (const uint64_t seq : {uint64_t{4}, uint64_t{6}, kMaxSenderSeq}) {
    timeline_.CloseNewerSeq(Private(seq));
    EXPECT_EQ(Now(), (At{0, 0, 0, kOk})) << seq;
  }
  timeline_.CloseNewerSeq(Private(5));
  EXPECT_EQ(Now(), (At{5, 5, 5, kOk}));
}

TEST_F(PrivateNumbersTest, NothingBetweenTwoNeighboursMovesTheRunPastThem) {
  Take({1, 5, 6, 9});
  EXPECT_FALSE(timeline_.CloseBetween(thread_id_, 1, kPeer, 6, 9).value()) << "2 to 4 are missing before them";
  EXPECT_EQ(Now(), (At{1, 1, 9, kGap}));
  EXPECT_FALSE(timeline_.CloseBetween(thread_id_, 1, kPeer, 1, 2).value());
  EXPECT_TRUE(timeline_.CloseBetween(thread_id_, 1, kPeer, 1, 5).value());
  EXPECT_EQ(Now(), (At{6, 1, 9, kGap}));
  EXPECT_TRUE(timeline_.CloseBetween(thread_id_, 1, kPeer, 6, 9).value());
  EXPECT_EQ(Now(), (At{9, 1, 9, kOk}));
  Take({3});
  EXPECT_EQ(Now(), (At{9, 1, 9, kOk})) << "one that comes late all the same is taken";
}

TEST_F(PrivateNumbersTest, TheRunMovesPastANumberOnlyFromWhereItStands) {
  Take({5, 9});
  EXPECT_FALSE(timeline_.CloseBetween(thread_id_, 1, kPeer, 6, 9).value()) << "6 is not held here";
  EXPECT_TRUE(timeline_.CloseBetween(thread_id_, 1, kPeer, 4, 7).value());
  EXPECT_EQ(Now(), (At{6, 5, 9, kGap}));
}

TEST_F(PrivateNumbersTest, TheFloorIsANeighbourToo) {
  Clear(4);
  Take({7});
  EXPECT_TRUE(timeline_.CloseBetween(thread_id_, 1, kPeer, 4, 7).value());
  EXPECT_EQ(Now(), (At{7, 7, 7, kOk}));
}

TEST_F(PrivateNumbersTest, ThePersonEndsAGapAndLateOnesAreStillTaken) {
  Take({1, 4, 9});
  ASSERT_TRUE(timeline_.EndGap(thread_id_, 1));
  EXPECT_EQ(Now(), (At{9, 1, 9, kOk}));
  Take({2, 10});
  EXPECT_EQ(Now(), (At{10, 1, 10, kOk}));
  ASSERT_TRUE(timeline_.EndGap(thread_id_, 1));
  EXPECT_EQ(Now(), (At{10, 1, 10, kOk}));
}

// A state an earlier release kept: a list of closed numbers, and no gap shown while one is there.
TEST_F(PrivateNumbersTest, AnEarlierReleasesStateIsReadByItsRows) {
  Take({1, 4, 5});
  PeerSyncState state = State();
  state.phase = PeerSyncPhase::Ok;
  state.empty_closed_seqs = {3};
  ASSERT_TRUE(store_.SetPeerSyncState(thread_id_, 1, state));
  Take({6});
  EXPECT_EQ(Now(), (At{1, 1, 6, kGap}));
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
