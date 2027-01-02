#include "messaging/ChatSyncLogic.h"

#include "delivery/types/MessagingLimits.h"

#include <algorithm>
#include "messaging/types/Names.h"

namespace pp::messaging::chat_sync {

std::string SeqOwner(const Thread& thread) {
  return thread.participant_contact_ids.empty() ? thread.peer_identity_value : thread.participant_contact_ids.front();
}

std::optional<uint64_t> TailMinSeq(const PeerSyncState& state) {
  if (state.loaded_max_seq == 0) {
    return std::nullopt;
  }
  return state.loaded_max_seq + 1;
}

std::optional<SeqRange> KnownGap(const PeerSyncState& state) {
  if (state.phase != PeerSyncPhase::Gap || state.loaded_max_seq <= state.contiguous_peer_seq + 1) {
    return std::nullopt;
  }
  return SeqRange{state.contiguous_peer_seq + 1, state.loaded_max_seq - 1};
}

std::optional<SeqRange> ClampGapRange(const uint64_t gap_min, const uint64_t gap_max,
                                      const uint64_t history_floor_seq) {
  if (gap_max < gap_min) {
    return std::nullopt;
  }
  const uint64_t clamped_min = std::max(gap_min, history_floor_seq + 1);
  if (clamped_min > gap_max) {
    return std::nullopt;
  }
  return SeqRange{clamped_min, std::min(gap_max, clamped_min + kMaxGapRepairSeqSpan - 1)};
}

std::optional<uint64_t> OlderBackfillMaxSeq(const PeerSyncState& state) {
  if (state.loaded_min_seq <= state.history_floor_seq + 1) {
    return std::nullopt;
  }
  return state.loaded_min_seq - 1;
}

void BoundHistoryRequest(ChatHistoryRequest& request, const uint64_t history_floor_seq,
                         const std::optional<uint64_t> min_seq, const std::optional<uint64_t> max_seq,
                         const size_t limit) {
  request.limit = std::min(limit, kMaxPollBatchMessages);
  if (min_seq) {
    request.min_sender_seq = std::max(*min_seq, history_floor_seq + 1);
  } else if (history_floor_seq > 0) {
    request.min_sender_seq = history_floor_seq + 1;
  } else {
    request.min_sender_seq.reset();
  }
  request.max_sender_seq = max_seq;
}

size_t HistoryResponseCap(const ChatHistoryRequest& request) {
  return std::min<size_t>(request.limit == 0 ? kMaxPollBatchMessages : request.limit, kMaxPollBatchMessages);
}

void PutInOrder(std::vector<RelayEnvelope>& messages, const bool older) {
  std::ranges::stable_sort(messages, [older](const RelayEnvelope& a, const RelayEnvelope& b) {
    return older ? a.sender_seq > b.sender_seq : a.sender_seq < b.sender_seq;
  });
}

std::optional<uint64_t> NextPageMin(const ChatHistoryRequest& request, const PeerSyncState& state,
                                    const bool has_more) {
  if (!has_more || !request.min_sender_seq) {
    return std::nullopt;
  }
  const uint64_t next = state.contiguous_peer_seq + 1;
  const bool done = request.max_sender_seq ? next > *request.max_sender_seq : state.phase == PeerSyncPhase::Gap;
  return next > *request.min_sender_seq && !done ? std::optional<uint64_t>(next) : std::nullopt;
}

bool AuthorizedOlderBackfill(const ChatHistoryRequest& request, const PeerSyncState& state) {
  return request.max_sender_seq && state.loaded_min_seq > 0 && *request.max_sender_seq < state.loaded_min_seq;
}

std::optional<Hole> NextHole(const PeerSyncState& state, const uint64_t from, const HeldFrom& held,
                             const HeldUpTo& held_up_to) {
  if (state.phase != PeerSyncPhase::Gap) {
    return std::nullopt;
  }
  const uint64_t run = std::max(state.contiguous_peer_seq, state.history_floor_seq);
  uint64_t passed = std::max(from, run);
  const auto below = [&]() {
    // Nothing held yet (the run began with a message refused): the floor, or the run itself.
    const uint64_t start = state.history_floor_seq > 0 ? state.history_floor_seq : std::max<uint64_t>(run, 1);
    return std::max(held_up_to(passed).value_or(start), state.history_floor_seq);
  };
  constexpr size_t kPage = 100;
  for (size_t rows = 0; rows < kMaxRowsPassed && passed < state.loaded_max_seq; rows += kPage) {
    const std::vector<uint64_t> page = held(passed + 1, kPage);
    for (const uint64_t seq : page) {
      if (seq > passed + 1) {
        return Hole{below(), seq};
      }
      passed = seq;
    }
    if (page.size() < kPage) {
      return passed < state.loaded_max_seq ? std::optional(Hole{below(), std::nullopt}) : std::nullopt;
    }
  }
  return std::nullopt;
}

std::optional<uint64_t> AskOnFrom(const ChatHistoryRequest& request, const uint64_t last, const bool has_more) {
  const uint64_t asked_from = request.min_sender_seq.value_or(0);
  if (!has_more || last < asked_from || last >= kMaxSenderSeq) {
    return std::nullopt;
  }
  if (request.max_sender_seq && last + 1 >= *request.max_sender_seq) {
    return std::nullopt;
  }
  return last > asked_from ? last : last + 1;
}

void CloseEmptyGap(PeerSyncState& state, const uint64_t min_seq, const uint64_t max_seq) {
  for (uint64_t seq = min_seq; seq <= max_seq; ++seq) {
    if (std::find(state.empty_closed_seqs.begin(), state.empty_closed_seqs.end(), seq) ==
        state.empty_closed_seqs.end()) {
      state.empty_closed_seqs.push_back(seq);
    }
  }
  state.contiguous_peer_seq = std::max(state.contiguous_peer_seq, max_seq);
  if (state.phase == PeerSyncPhase::Gap) {
    state.phase = PeerSyncPhase::Ok;
  }
}

} // namespace pp::messaging::chat_sync
