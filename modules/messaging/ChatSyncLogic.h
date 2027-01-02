#pragma once

#include "delivery/types/ChatHistoryTypes.h"
#include "delivery/types/SyncStateTypes.h"
#include "conversation/types/ThreadTypes.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * Pure chat-history sync rules over a thread's peer watermarks: which sender sequences a tail sync, a gap repair or an
 * older backfill asks for, and how an answer moves the watermarks. ChatSyncWorkflow runs the fetches and ingests
 * through the receive pipeline.
 */
namespace chat_sync {

/** An inclusive range of the peer's sender sequences. */
struct SeqRange {
  uint64_t min = 0;
  uint64_t max = 0;
  bool operator==(const SeqRange&) const = default;
};

/** Whose sender sequences the thread counts: its first participant, else the peer. */
std::string SeqOwner(const Thread& thread);

/** A tail sync asks for what follows the newest loaded message (all, when none is loaded). */
std::optional<uint64_t> TailMinSeq(const PeerSyncState& state);

/** The known gap: between the contiguous run and the newest loaded message, while in Gap. */
std::optional<SeqRange> KnownGap(const PeerSyncState& state);

/**
 * A public chat's gap repair's range: above the history floor and at most kMaxGapRepairSeqSpan long (the rest
 * comes on the next repair); none when nothing above the floor is missing.
 */
std::optional<SeqRange> ClampGapRange(uint64_t gap_min, uint64_t gap_max, uint64_t history_floor_seq);

/** An older backfill asks below the oldest loaded message, down to the floor; none at the floor. */
std::optional<uint64_t> OlderBackfillMaxSeq(const PeerSyncState& state);

/** A request's bounds: never at or below the history floor; the limit at most a poll batch. */
void BoundHistoryRequest(ChatHistoryRequest& request, uint64_t history_floor_seq, std::optional<uint64_t> min_seq,
                         std::optional<uint64_t> max_seq, size_t limit);

/** No more of an answer is taken than was asked for, and never past a poll batch. */
size_t HistoryResponseCap(const ChatHistoryRequest& request);

/**
 * The messages of an answer in the order they are taken, whoever sent them in whichever: above the run oldest first,
 * each following the last; older rows (AuthorizedOlderBackfill) newest first, each joining on to the oldest loaded.
 */
void PutInOrder(std::vector<RelayEnvelope>& messages, bool older);

/**
 * Where a public chat's sync that goes up from a number asks on after a page: past the contiguous run. None when the
 * answer has no more, the range is done, the page left one missing below the newest it brought (no upper bound: the gap
 * is its own ask), or the run did not get past the lower bound: an answerer that always has more without bringing what
 * was asked for is asked once.
 */
std::optional<uint64_t> NextPageMin(const ChatHistoryRequest& request, const PeerSyncState& state, bool has_more);

/** The request reaches below the oldest loaded message: older rows it brings are wanted. */
bool AuthorizedOlderBackfill(const ChatHistoryRequest& request, const PeerSyncState& state);

/** What is missing of a private chat's numbers between two held: asked for with both, which the answer then has too. */
struct Hole {
  /** The nearest number held before it, or the floor. */
  uint64_t below = 0;
  /** The nearest number held after it; none: nothing after it is held yet. */
  std::optional<uint64_t> above;
  bool operator==(const Hole&) const = default;
};

/** What a chat holds of the peer's numbers. */
struct HeldNumbers {
  /** The last one held one after another from `first` on, `last` at most; the one before `first`: it is not held. */
  std::function<uint64_t(uint64_t first, uint64_t last)> in_turn;
  /** The nearest one held from `first` on; none: nothing is. */
  std::function<std::optional<uint64_t>(uint64_t first)> from;
  /** The nearest one held up to `last`; none: nothing is. */
  std::function<std::optional<uint64_t>(uint64_t last)> up_to;
};

/** A private chat's first hole past `from` (0: past its run), while it is in Gap. */
std::optional<Hole> NextHole(const PeerSyncState& state, uint64_t from, const HeldNumbers& held);

/**
 * Where a private chat's sync asks on after a page that ended with `last`: from that message on, so that the next page
 * says what follows it; past it when the page brought nothing after where it was asked from. None when there is no
 * more.
 */
std::optional<uint64_t> AskOnFrom(const ChatHistoryRequest& request, uint64_t last, bool has_more);

/** A public chat's peer has nothing in [min, max] (it answered empty and has nothing after): close it. */
void CloseEmptyGap(PeerSyncState& state, uint64_t min_seq, uint64_t max_seq);

} // namespace chat_sync
} // namespace pp::messaging
