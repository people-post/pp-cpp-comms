// The chat-history sync rules over a thread's peer watermarks (ChatSyncWorkflow runs the fetches).
#include "messaging/ChatSyncLogic.h"

#include "delivery/types/MessagingLimits.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <optional>
#include <set>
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

/** The holes of a private chat holding `held`, found one after another as a sync finds them. */
std::vector<chat_sync::Hole> HolesOf(const std::set<uint64_t>& held, const PeerSyncState& state,
                                     size_t* asks = nullptr) {
  const chat_sync::HeldNumbers numbers{.in_turn =
                                           [&](const uint64_t first, const uint64_t last) {
                                             if (asks) {
                                               ++*asks;
                                             }
                                             uint64_t through = first - 1;
                                             for (auto it = held.lower_bound(first);
                                                  it != held.end() && *it <= last && *it == through + 1; ++it) {
                                               through = *it;
                                             }
                                             return through;
                                           },
                                       .from = [&](const uint64_t first) -> std::optional<uint64_t> {
                                         const auto at = held.lower_bound(first);
                                         return at == held.end() ? std::nullopt : std::optional(*at);
                                       },
                                       .up_to = [&](const uint64_t last) -> std::optional<uint64_t> {
                                         const auto after = held.upper_bound(last);
                                         return after == held.begin() ? std::nullopt : std::optional(*std::prev(after));
                                       }};
  std::vector<chat_sync::Hole> holes;
  uint64_t passed = 0;
  while (const auto hole = chat_sync::NextHole(state, passed, numbers)) {
    holes.push_back(*hole);
    if (!hole->above) {
      break;
    }
    passed = *hole->above;
  }
  return holes;
}

TEST(ChatSyncLogicTest, APrivateChatsHolesAreNamedByTheirNeighbours) {
  using chat_sync::Hole;
  using Holes = std::vector<Hole>;
  constexpr uint64_t kMost = std::numeric_limits<uint64_t>::max();
  const struct {
    const char* what;
    std::set<uint64_t> held;
    uint64_t run;
    uint64_t newest;
    uint64_t floor;
    Holes holes;
  } rows[] = {
      {"one missing", {1, 3}, 1, 3, 0, {{1, 3}}},
      {"two holes", {1, 3, 4, 9}, 1, 9, 0, {{1, 3}, {4, 9}}},
      {"a chat that began at 5", {5, 8}, 5, 8, 0, {{5, 8}}},
      {"cleared up to 4, then 7", {7}, 4, 7, 4, {{4, 7}}},
      {"cleared up to 4, the run not written yet", {7}, 0, 7, 4, {{4, 7}}},
      {"a row still held below what was cleared", {2, 7}, 4, 7, 4, {{4, 7}}},
      {"a run that went on past a number it does not hold", {1, 5}, 3, 5, 0, {{1, 5}}},
      {"nothing held below", {7}, 3, 7, 0, {{3, 7}}},
      {"a newest one known and not held", {1, 2}, 1, 6, 0, {{2, std::nullopt}}},
      {"a step to the highest number", {1, kMaxSenderSeq}, 1, kMaxSenderSeq, 0, {{1, kMaxSenderSeq}}},
      {"a step to the type's most", {1, kMost}, 1, kMost, 0, {{1, kMost}}},
  };
  for (const auto& row : rows) {
    SCOPED_TRACE(row.what);
    PeerSyncState state;
    state.contiguous_peer_seq = row.run;
    state.loaded_max_seq = row.newest;
    state.history_floor_seq = row.floor;
    state.phase = PeerSyncPhase::Gap;
    size_t asks = 0;
    EXPECT_EQ(HolesOf(row.held, state, &asks), row.holes);
    EXPECT_LE(asks, row.holes.size() + 1);
    state.phase = PeerSyncPhase::Ok;
    EXPECT_TRUE(HolesOf(row.held, state).empty()) << "in no gap";
  }
}

TEST(ChatSyncLogicTest, APrivateChatIsAskedOnFromTheLastMessageOfAPage) {
  using Seq = std::optional<uint64_t>;
  ChatHistoryRequest request;
  request.min_sender_seq = 5;
  EXPECT_EQ(chat_sync::AskOnFrom(request, 9, true), Seq(9)) << "what follows it is then next to it on one page";
  EXPECT_EQ(chat_sync::AskOnFrom(request, 9, false), std::nullopt) << "no more";
  EXPECT_EQ(chat_sync::AskOnFrom(request, 5, true), Seq(6)) << "a page of that one message";
  EXPECT_EQ(chat_sync::AskOnFrom(request, 4, true), std::nullopt) << "nothing of what was asked for";
  EXPECT_EQ(chat_sync::AskOnFrom(request, 0, true), std::nullopt) << "nothing at all";
  EXPECT_EQ(chat_sync::AskOnFrom(request, kMaxSenderSeq, true), std::nullopt) << "no number after it";
  EXPECT_EQ(chat_sync::AskOnFrom(request, std::numeric_limits<uint64_t>::max(), true), std::nullopt);
  request.max_sender_seq = 11;
  EXPECT_EQ(chat_sync::AskOnFrom(request, 9, true), Seq(9));
  EXPECT_EQ(chat_sync::AskOnFrom(request, 10, true), std::nullopt) << "the range is done";
  request.max_sender_seq = std::numeric_limits<uint64_t>::max();
  EXPECT_EQ(chat_sync::AskOnFrom(request, 9, true), Seq(9));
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
