#include "conversation/E2eIngestClassifier.h"
#include "core/crypto/CryptoConstants.h"

#include <gtest/gtest.h>

#include <limits>
#include <string>
#include "conversation/types/Names.h"

TEST(E2eIngestClassifierTest, ContiguousTailAccepted) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 1;
  input.session_epoch = 1;
  input.message_id = "msg-1";
  input.chat_target_epoch = 1;
  input.sync_state = DefaultPeerSyncState();

  ReplayWindow window(32);
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::AcceptBootstrap);
  EXPECT_TRUE(result.persist_message);
  EXPECT_EQ(result.sync_state.contiguous_peer_seq, 1u);
}

TEST(E2eIngestClassifierTest, BelowFloorSilentlyDiscarded) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 3;
  input.session_epoch = 1;
  input.message_id = "msg-3";
  input.chat_target_epoch = 1;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.history_floor_seq = 5;

  ReplayWindow window(32);
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::SilentDiscard);
  EXPECT_FALSE(result.persist_message);
}

TEST(E2eIngestClassifierTest, GapWithinReplayWindowAccepted) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 3;
  input.session_epoch = 1;
  input.message_id = "msg-3";
  input.chat_target_epoch = 1;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 1;
  input.sync_state.loaded_max_seq = 1;

  ReplayWindow window(32);
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::AcceptGap);
  EXPECT_TRUE(result.persist_message);
  EXPECT_EQ(result.sync_state.phase, PeerSyncPhase::Gap);
}

TEST(E2eIngestClassifierTest, SeqConflictMarksCompromised) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 2;
  input.session_epoch = 1;
  input.message_id = "msg-new";
  input.chat_target_epoch = 1;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 2;
  input.existing_message_id_at_seq = "msg-old";
  input.strict_mode = true;

  ReplayWindow window(32);
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::SoftCompromised);
  EXPECT_EQ(result.sync_state.phase, PeerSyncPhase::Compromised);
}

TEST(E2eIngestClassifierTest, RelaxedSeqConflictKeepsFirstSeen) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 2;
  input.session_epoch = 1;
  input.message_id = "msg-new";
  input.chat_target_epoch = 1;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 2;
  input.existing_message_id_at_seq = "msg-old";
  input.strict_mode = false;

  ReplayWindow window(32);
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::SilentDiscard);
  EXPECT_NE(result.sync_state.phase, PeerSyncPhase::Compromised);
}

TEST(E2eIngestClassifierTest, RelaxedClearsCompromisedLatchAndAcceptsContiguous) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 6;
  input.session_epoch = 1;
  input.message_id = "msg-6";
  input.chat_target_epoch = 1;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 5;
  input.sync_state.loaded_min_seq = 1;
  input.sync_state.loaded_max_seq = 5;
  input.sync_state.phase = PeerSyncPhase::Compromised;
  input.strict_mode = false;

  ReplayWindow window(32);
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::AcceptContiguous);
  EXPECT_TRUE(result.persist_message);
  EXPECT_EQ(result.sync_state.phase, PeerSyncPhase::Ok);
  EXPECT_EQ(result.sync_state.contiguous_peer_seq, 6u);
}

TEST(E2eIngestClassifierTest, StrictCompromisedLatchBlocksFurtherIngest) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 6;
  input.session_epoch = 1;
  input.message_id = "msg-6";
  input.chat_target_epoch = 1;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 5;
  input.sync_state.phase = PeerSyncPhase::Compromised;
  input.strict_mode = true;

  ReplayWindow window(32);
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::SoftCompromised);
  EXPECT_FALSE(result.persist_message);
}

TEST(E2eIngestClassifierTest, RelaxedRewindAcceptsWithoutLoweringContiguous) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 2;
  input.session_epoch = 1;
  input.message_id = "msg-2";
  input.chat_target_epoch = 1;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 5;
  input.sync_state.loaded_min_seq = 3;
  input.sync_state.loaded_max_seq = 5;
  input.strict_mode = false;

  ReplayWindow window(32);
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::AcceptBackfill);
  EXPECT_TRUE(result.persist_message);
  EXPECT_EQ(result.sync_state.contiguous_peer_seq, 5u);
  EXPECT_EQ(result.sync_state.loaded_min_seq, 2u);
}

TEST(E2eIngestClassifierTest, LateFillAcceptedWhenSeqWasEmptyClosed) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 2;
  input.session_epoch = 1;
  input.message_id = "msg-2";
  input.chat_target_epoch = 1;
  input.strict_mode = false;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 1;
  input.sync_state.loaded_max_seq = 1;
  input.sync_state.empty_closed_seqs = {2};

  ReplayWindow window(32);
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::AcceptLateFill);
  EXPECT_TRUE(result.persist_message);
  EXPECT_EQ(result.sync_state.contiguous_peer_seq, 2u);
  EXPECT_TRUE(result.sync_state.empty_closed_seqs.empty());
}

TEST(E2eIngestClassifierTest, AuthorizedBackfillAcceptsOlderSeqBelowContiguous) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 3;
  input.session_epoch = 1;
  input.message_id = "msg-3";
  input.chat_target_epoch = 1;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 5;
  input.sync_state.loaded_min_seq = 5;
  input.sync_state.loaded_max_seq = 5;
  input.authorized_older_backfill = true;

  ReplayWindow window(32);
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::AcceptBackfill);
  EXPECT_TRUE(result.persist_message);
  EXPECT_EQ(result.sync_state.contiguous_peer_seq, 5u);
  EXPECT_EQ(result.sync_state.loaded_min_seq, 3u);
}

// Replay windows live in memory; after a restart the window starts at 0 while the persisted
// state says 50 messages came in order. A public chat's message 52 arriving before 51 is a gap to fill.
TEST(E2eIngestClassifierTest, AGapAfterARestartIsAGapNotACompromise) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 52;
  input.session_epoch = 1;
  input.message_id = "msg-52";
  input.chat_target_epoch = 1;
  input.strict_mode = false;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 50;
  input.sync_state.loaded_max_seq = 50;

  ReplayWindow fresh(32); // what a restarted app holds
  const IngestClassifierResult gap = E2eIngestClassifier::Classify(input, fresh);
  EXPECT_EQ(gap.decision, IngestDecision::AcceptGap);
  EXPECT_NE(gap.sync_state.phase, PeerSyncPhase::Compromised);

  input.sender_seq = 51;
  input.message_id = "msg-51";
  input.sync_state = gap.sync_state;
  const IngestClassifierResult filled = E2eIngestClassifier::Classify(input, fresh);
  EXPECT_TRUE(filled.persist_message);
  EXPECT_EQ(filled.sync_state.contiguous_peer_seq, 52u) << "51 closes the gap up to 52";
}

// A gap's message the window can place moves the contiguous tail up to what the window holds in order; the thread is
// out of its gap only when nothing above that tail is missing. Here the window holds 1..5 while the thread says 3:
// 8 arrives, the tail moves to 5, and 6 and 7 are still missing.
TEST(E2eIngestClassifierTest, AGapStaysAGapWhileMessagesAboveTheTailAreMissing) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 8;
  input.session_epoch = 1;
  input.message_id = "msg-8";
  input.chat_target_epoch = 1;
  input.strict_mode = false;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 3;
  input.sync_state.loaded_min_seq = 1;
  input.sync_state.loaded_max_seq = 5;
  input.sync_state.phase = PeerSyncPhase::Gap;

  ReplayWindow window(32);
  for (uint64_t seq = 1; seq <= 5; ++seq) {
    ASSERT_TRUE(window.Accept(seq));
  }
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::AcceptGap);
  EXPECT_TRUE(result.persist_message);
  EXPECT_EQ(result.sync_state.contiguous_peer_seq, 5u);
  EXPECT_EQ(result.sync_state.loaded_max_seq, 8u);
  EXPECT_EQ(result.sync_state.phase, PeerSyncPhase::Gap) << "6 and 7 are still missing";
}

// The next message in order does not end a gap that goes on past it, however far the newest one is: in a relaxed chat
// that can be any number, and the tail still goes on message by message.
TEST(E2eIngestClassifierTest, TheNextInOrderDoesNotEndAGapThatGoesOn) {
  using namespace pp::conversation;

  for (const uint64_t newest : {uint64_t{6}, std::numeric_limits<uint64_t>::max()}) {
    IngestClassifierInput input;
    input.session_epoch = 1;
    input.chat_target_epoch = 1;
    input.strict_mode = false;
    input.sync_state = DefaultPeerSyncState();
    input.sync_state.contiguous_peer_seq = 3;
    input.sync_state.loaded_min_seq = 1;
    input.sync_state.loaded_max_seq = newest;
    input.sync_state.phase = PeerSyncPhase::Gap;
    ReplayWindow window(32);
    for (const uint64_t seq : {4u, 5u}) {
      input.sender_seq = seq;
      input.message_id = "msg-" + std::to_string(seq);
      const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
      EXPECT_EQ(result.decision, IngestDecision::AcceptContiguous);
      EXPECT_EQ(result.sync_state.contiguous_peer_seq, seq);
      EXPECT_EQ(result.sync_state.phase, PeerSyncPhase::Gap);
      input.sync_state = result.sync_state;
    }
  }
}

// The same branch with nothing left missing: the window holds 1..5 and 7, the thread says 3 and has 7 stored; 6
// arrives and fills the last hole, so the tail reaches 7 and the gap is over.
TEST(E2eIngestClassifierTest, AGapEndsWhenTheTailReachesTheHighestStoredSeq) {
  using namespace pp::conversation;

  IngestClassifierInput input;
  input.sender_seq = 6;
  input.session_epoch = 1;
  input.message_id = "msg-6";
  input.chat_target_epoch = 1;
  input.strict_mode = false;
  input.sync_state = DefaultPeerSyncState();
  input.sync_state.contiguous_peer_seq = 3;
  input.sync_state.loaded_min_seq = 1;
  input.sync_state.loaded_max_seq = 7;
  input.sync_state.phase = PeerSyncPhase::Gap;

  ReplayWindow window(32);
  for (uint64_t seq = 1; seq <= 5; ++seq) {
    ASSERT_TRUE(window.Accept(seq));
  }
  ASSERT_TRUE(window.Accept(7));
  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, window);
  EXPECT_EQ(result.decision, IngestDecision::AcceptGap);
  EXPECT_TRUE(result.persist_message);
  EXPECT_EQ(result.sync_state.contiguous_peer_seq, 7u);
  EXPECT_EQ(result.sync_state.loaded_max_seq, 7u);
  EXPECT_EQ(result.sync_state.phase, PeerSyncPhase::Ok);
}

TEST(E2eIngestClassifierTest, AnEpochAdvanceIsAcceptedForAPassiveAdopt) {
  using namespace pp::conversation;

  ReplayWindow replay_window(kReplayWindowSize);
  IngestClassifierInput input;
  input.sender_seq = 1;
  input.session_epoch = 2;
  input.message_id = "peer-msg";
  input.sync_state = DefaultPeerSyncState();
  input.chat_target_epoch = 1;
  input.strict_mode = true;

  const IngestClassifierResult result = E2eIngestClassifier::Classify(input, replay_window);
  EXPECT_EQ(result.decision, IngestDecision::AcceptEpochAdvance);
  EXPECT_TRUE(result.persist_message);
  EXPECT_EQ(result.sync_state.contiguous_peer_seq, 1u);
}

// A private chat counts from 1, so the ones before are missing; any other chat begins where it begins.
TEST(E2eIngestClassifierTest, TheFirstOfAnEpochPastNumberOneIsAGapInAPrivateChatOnly) {
  using namespace pp::conversation;

  for (const bool private_chat : {true, false}) {
    SCOPED_TRACE(private_chat ? "a private chat" : "another chat");
    ReplayWindow replay_window(kReplayWindowSize);
    IngestClassifierInput input;
    input.sender_seq = 3;
    input.session_epoch = 2;
    input.message_id = "peer-msg";
    input.sync_state = DefaultPeerSyncState();
    input.chat_target_epoch = 1;
    input.strict_mode = private_chat;

    const IngestClassifierResult result = E2eIngestClassifier::Classify(input, replay_window);
    EXPECT_EQ(result.decision, IngestDecision::AcceptEpochAdvance);
    EXPECT_EQ(result.opens_gap, private_chat);
    EXPECT_EQ(result.sync_state.phase, private_chat ? PeerSyncPhase::Gap : PeerSyncPhase::Ok);
    EXPECT_EQ(result.sync_state.contiguous_peer_seq, private_chat ? 0u : 3u);
    EXPECT_EQ(result.sync_state.loaded_max_seq, 3u);
  }
}
