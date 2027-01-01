// The chat-history sync rules over a thread's peer watermarks (ChatSyncWorkflow runs the fetches).
#include "messaging/ChatSyncLogic.h"

#include "delivery/types/MessagingLimits.h"

#include <gtest/gtest.h>

#include <limits>
#include <optional>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {
namespace {

using chat_sync::SeqRange;

TEST(ChatSyncLogicTest, WhatEachSyncAsksFor) {
  PeerSyncState state;
  EXPECT_EQ(chat_sync::TailMinSeq(state), std::nullopt) << "nothing loaded: everything";
  state.loaded_min_seq = 40;
  state.loaded_max_seq = 50;
  state.contiguous_peer_seq = 44;
  EXPECT_EQ(chat_sync::TailMinSeq(state), std::optional<uint64_t>(51));
  EXPECT_EQ(chat_sync::KnownGap(state), std::nullopt) << "not in Gap";
  state.phase = PeerSyncPhase::Gap;
  EXPECT_EQ(chat_sync::KnownGap(state), (SeqRange{45, 49}));
  state.contiguous_peer_seq = 49;
  EXPECT_EQ(chat_sync::KnownGap(state), std::nullopt) << "only the newest is past the run";

  EXPECT_EQ(chat_sync::OlderBackfillMaxSeq(state), std::optional<uint64_t>(39));
  state.history_floor_seq = 39;
  EXPECT_EQ(chat_sync::OlderBackfillMaxSeq(state), std::nullopt) << "at the floor";
}

TEST(ChatSyncLogicTest, AGapRepairStaysAboveTheFloorAndBounded) {
  EXPECT_EQ(chat_sync::ClampGapRange(5, 4, 0), std::nullopt);
  EXPECT_EQ(chat_sync::ClampGapRange(1, 10, 0), (SeqRange{1, 10}));
  EXPECT_EQ(chat_sync::ClampGapRange(1, 10, 6), (SeqRange{7, 10}));
  EXPECT_EQ(chat_sync::ClampGapRange(1, 10, 10), std::nullopt) << "all below the floor";
  EXPECT_EQ(chat_sync::ClampGapRange(1, 10000, 0), (SeqRange{1, kMaxGapRepairSeqSpan})) << "the rest next time";
}

TEST(ChatSyncLogicTest, RequestBoundsAndAnswerCap) {
  ChatHistoryRequest request;
  chat_sync::BoundHistoryRequest(request, 10, std::optional<uint64_t>(3), std::optional<uint64_t>(20), 1000);
  EXPECT_EQ(request.min_sender_seq, std::optional<uint64_t>(11)) << "never at or below the floor";
  EXPECT_EQ(request.max_sender_seq, std::optional<uint64_t>(20));
  EXPECT_EQ(request.limit, kMaxPollBatchMessages);
  chat_sync::BoundHistoryRequest(request, 0, std::nullopt, std::nullopt, 7);
  EXPECT_EQ(request.min_sender_seq, std::nullopt);
  EXPECT_EQ(chat_sync::HistoryResponseCap(request), 7u);
  request.limit = 0;
  EXPECT_EQ(chat_sync::HistoryResponseCap(request), kMaxPollBatchMessages);

  PeerSyncState state;
  state.loaded_min_seq = 40;
  request.max_sender_seq = 39;
  EXPECT_TRUE(chat_sync::AuthorizedOlderBackfill(request, state));
  request.max_sender_seq = 40;
  EXPECT_FALSE(chat_sync::AuthorizedOlderBackfill(request, state));
}

TEST(ChatSyncLogicTest, APageIsPutInTheOrderItIsTaken) {
  const auto seqs = [](const std::vector<uint64_t>& order, bool older) {
    std::vector<RelayEnvelope> page;
    for (const uint64_t seq : order) {
      page.emplace_back().sender_seq = seq;
    }
    chat_sync::PutInOrder(page, older);
    std::vector<uint64_t> result;
    for (const RelayEnvelope& envelope : page) {
      result.push_back(envelope.sender_seq);
    }
    return result;
  };
  for (const std::vector<uint64_t>& order : {std::vector<uint64_t>{2, 3, 4}, {4, 3, 2}, {3, 4, 2}}) {
    EXPECT_EQ(seqs(order, false), (std::vector<uint64_t>{2, 3, 4}));
    EXPECT_EQ(seqs(order, true), (std::vector<uint64_t>{4, 3, 2}));
  }
  EXPECT_TRUE(seqs({}, false).empty());
}

TEST(ChatSyncLogicTest, TheNextPageStartsPastTheRunThePageMoved) {
  using Seq = std::optional<uint64_t>;
  ChatHistoryRequest request;
  PeerSyncState state;
  state.contiguous_peer_seq = 9;
  EXPECT_EQ(chat_sync::NextPageMin(request, state, true), std::nullopt) << "no lower bound: not a sync going up";

  // What follows a number.
  request.min_sender_seq = 9;
  EXPECT_EQ(chat_sync::NextPageMin(request, state, true), Seq(10));
  EXPECT_EQ(chat_sync::NextPageMin(request, state, false), std::nullopt) << "no more";
  state.phase = PeerSyncPhase::Gap;
  EXPECT_EQ(chat_sync::NextPageMin(request, state, true), std::nullopt) << "one is missing below what the page brought";
  state.phase = PeerSyncPhase::Ok;
  request.min_sender_seq = 10;
  EXPECT_EQ(chat_sync::NextPageMin(request, state, true), std::nullopt) << "the page did not move the run";
  state.contiguous_peer_seq = std::numeric_limits<uint64_t>::max();
  EXPECT_EQ(chat_sync::NextPageMin(request, state, true), std::nullopt) << "no number after the last";

  // A gap's range.
  state.contiguous_peer_seq = 9;
  state.phase = PeerSyncPhase::Gap;
  request.min_sender_seq = 5;
  request.max_sender_seq = 10;
  EXPECT_EQ(chat_sync::NextPageMin(request, state, true), Seq(10));
  request.max_sender_seq = 9;
  EXPECT_EQ(chat_sync::NextPageMin(request, state, true), std::nullopt) << "the range is done";
  request.min_sender_seq = 10;
  request.max_sender_seq = 30;
  EXPECT_EQ(chat_sync::NextPageMin(request, state, true), std::nullopt) << "the page did not move the run";
}

TEST(ChatSyncLogicTest, WatermarksMove) {
  PeerSyncState state;
  state.phase = PeerSyncPhase::Gap;
  state.contiguous_peer_seq = 3;
  state.loaded_max_seq = 9;
  chat_sync::CloseEmptyGap(state, 4, 5);
  EXPECT_EQ(state.contiguous_peer_seq, 5u);
  EXPECT_EQ(state.empty_closed_seqs, (std::vector<uint64_t>{4, 5}));
  EXPECT_EQ(state.phase, PeerSyncPhase::Ok);

  Thread thread;
  thread.peer_identity_value = "account:p";
  EXPECT_EQ(chat_sync::SeqOwner(thread), "account:p");
  thread.participant_contact_ids = {"contact-1"};
  EXPECT_EQ(chat_sync::SeqOwner(thread), "contact-1");
}

} // namespace
} // namespace pp::messaging
