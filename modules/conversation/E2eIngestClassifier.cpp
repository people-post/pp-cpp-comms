#include "conversation/E2eIngestClassifier.h"

#include "core/crypto/CryptoConstants.h"
#include "delivery/types/MessagingLimits.h"

#include <algorithm>
#include "conversation/types/Names.h"

namespace pp::conversation {

namespace {

bool IsLateFill(const PeerSyncState& state, const uint64_t sender_seq) {
  return std::find(state.empty_closed_seqs.begin(), state.empty_closed_seqs.end(), sender_seq) !=
         state.empty_closed_seqs.end();
}

void RemoveLateFillSeq(PeerSyncState& state, const uint64_t sender_seq) {
  auto& seqs = state.empty_closed_seqs;
  seqs.erase(std::remove(seqs.begin(), seqs.end(), sender_seq), seqs.end());
}

/** Relaxed: accept inbound without lowering contiguous_peer_seq. */
void ApplyRelaxedPersist(PeerSyncState& state, const uint64_t sender_seq) {
  if (state.loaded_min_seq == 0 || sender_seq < state.loaded_min_seq) {
    state.loaded_min_seq = sender_seq;
  }
  if (sender_seq > state.loaded_max_seq) {
    state.loaded_max_seq = sender_seq;
  }
  if (sender_seq > state.contiguous_peer_seq) {
    state.contiguous_peer_seq = sender_seq;
  }
  RemoveLateFillSeq(state, sender_seq);
  if (state.phase == PeerSyncPhase::Compromised) {
    state.phase = PeerSyncPhase::Ok;
  }
}

/**
 * A private chat's message that nothing refused, at a number no row holds: its place in the one run of numbers. The run
 * begins at the first number seen, and at 1 in an epoch the peer moved to (`epoch_begins`).
 */
IngestClassifierResult PlaceInPrivateChat(const IngestClassifierInput& input, const bool epoch_begins = false) {
  IngestClassifierResult result;
  result.persist_message = true;
  result.sync_state = input.sync_state;
  PeerSyncState& state = result.sync_state;
  state.empty_closed_seqs.clear(); // no list of closed numbers is kept: the run is past them
  state.empty_closed_ranges.clear();
  const uint64_t seq = input.sender_seq;

  if (!epoch_begins && state.contiguous_peer_seq == 0 && state.loaded_max_seq == 0 && state.history_floor_seq == 0) {
    result.decision = IngestDecision::AcceptBootstrap;
    state.contiguous_peer_seq = state.loaded_min_seq = state.loaded_max_seq = seq;
    return result;
  }

  state.contiguous_peer_seq = std::max(state.contiguous_peer_seq, state.history_floor_seq);
  const uint64_t run = state.contiguous_peer_seq;
  const uint64_t oldest = state.loaded_min_seq;
  result.opens_gap = seq > run && seq - 1 > std::max(run, state.loaded_max_seq);
  if (seq > run) {
    const bool next = seq == run + 1;
    result.decision = next ? IngestDecision::AcceptContiguous : IngestDecision::AcceptGap;
    state.contiguous_peer_seq = next ? seq : run;
  } else if (oldest != 0 && seq >= oldest) {
    result.decision = IngestDecision::AcceptLateFill;
  } else if (input.authorized_older_backfill) {
    result.decision = IngestDecision::AcceptBackfill;
    result.asked_for = true;
  } else if (seq + 1 == oldest) {
    result.decision = IngestDecision::AcceptBackfill; // joined on to the oldest held: nothing between them is missing
  } else {
    result.decision = IngestDecision::AcceptGap;
    result.opens_gap = true;
    state.contiguous_peer_seq = seq;
  }
  state.loaded_min_seq = oldest == 0 ? seq : std::min(oldest, seq);
  state.loaded_max_seq = std::max(state.loaded_max_seq, seq);
  state.phase = state.contiguous_peer_seq < state.loaded_max_seq ? PeerSyncPhase::Gap : PeerSyncPhase::Ok;
  return result;
}

} // namespace

void E2eIngestClassifier::ApplyContiguousAdvance(PeerSyncState& state, const uint64_t sender_seq) {
  if (sender_seq > state.contiguous_peer_seq) {
    state.contiguous_peer_seq = sender_seq;
  }
  if (state.loaded_min_seq == 0 || sender_seq < state.loaded_min_seq) {
    state.loaded_min_seq = sender_seq;
  }
  if (sender_seq > state.loaded_max_seq) {
    state.loaded_max_seq = sender_seq;
  }
}

void E2eIngestClassifier::ApplyPersistedMessage(PeerSyncState& state, const uint64_t sender_seq) {
  ApplyContiguousAdvance(state, sender_seq);
  RemoveLateFillSeq(state, sender_seq);
  // The gap is over when nothing is missing up to the newest loaded message, not at its first filled part.
  if (state.phase == PeerSyncPhase::Gap && state.contiguous_peer_seq >= state.loaded_max_seq) {
    state.phase = PeerSyncPhase::Ok;
  }
}

void E2eIngestClassifier::ApplyBackfillMessage(PeerSyncState& state, const uint64_t sender_seq) {
  if (state.loaded_min_seq == 0 || sender_seq < state.loaded_min_seq) {
    state.loaded_min_seq = sender_seq;
  }
  if (sender_seq > state.loaded_max_seq) {
    state.loaded_max_seq = sender_seq;
  }
}

IngestClassifierResult E2eIngestClassifier::Classify(const IngestClassifierInput& input, ReplayWindow& replay_window) {
  IngestClassifierResult result;
  result.sync_state = input.sync_state;
  if (!input.strict_mode) {
    // The window is memory, the sync state is persisted: start the window where the thread is.
    replay_window.CatchUpTo(input.sync_state.contiguous_peer_seq);
  }

  if (input.has_message_id) {
    result.decision = IngestDecision::BenignDuplicate;
    return result;
  }

  if (input.sender_seq == 0) {
    result.decision = IngestDecision::HardReject;
    result.reason = "seq 0";
    return result;
  }

  if (input.sender_seq > kMaxSenderSeq) {
    result.decision = IngestDecision::HardReject;
    result.reason = "seq above the highest there is";
    return result;
  }

  const bool below_floor = input.sender_seq <= input.sync_state.history_floor_seq;
  if (below_floor && !(input.strict_mode && input.below_floor_open)) {
    result.decision = IngestDecision::SilentDiscard;
    result.reason = "below the cleared-history floor";
    return result;
  }

  if (input.session_epoch < input.chat_target_epoch) {
    result.decision = IngestDecision::HardReject;
    result.reason = "from a retired epoch";
    return result;
  }

  // Strict private e2e: compromised latches forever until rotate/pause UX.
  // Relaxed e2e_public/group: clear latch and continue classifying.
  if (input.sync_state.phase == PeerSyncPhase::Compromised) {
    if (input.strict_mode) {
      result.decision = IngestDecision::SoftCompromised;
      result.reason = "the private chat is marked compromised";
      return result;
    }
    result.sync_state.phase = PeerSyncPhase::Ok;
  }

  const bool another_removed = below_floor && input.another_removed_at_seq;
  if (another_removed || (input.existing_message_id_at_seq && *input.existing_message_id_at_seq != input.message_id)) {
    if (input.strict_mode) {
      result.decision = IngestDecision::SoftCompromised;
      result.sync_state.phase = PeerSyncPhase::Compromised;
      result.reason = another_removed ? "another message was removed at this seq" : "another message holds this seq";
      return result;
    }
    // LWW: keep first-seen (peer, epoch, sender_seq); discard conflicting inbound. A sender that lost its numbering
    // must start a new epoch, not rewind in this one.
    result.decision = IngestDecision::SilentDiscard;
    result.reason = "another message holds this seq (a sender rewound within the epoch)";
    return result;
  }

  if (input.session_epoch > input.chat_target_epoch) {
    if (input.strict_mode) {
      // The state is the new epoch's: nothing yet, or what came there and was refused.
      result = PlaceInPrivateChat(input, /*epoch_begins=*/true);
      result.opens_gap = result.sync_state.phase == PeerSyncPhase::Gap; // nothing was asked for in it before
    } else {
      result.persist_message = true;
      result.sync_state = DefaultPeerSyncState();
      result.sync_state.contiguous_peer_seq = input.sender_seq;
      result.sync_state.loaded_min_seq = input.sender_seq;
      result.sync_state.loaded_max_seq = input.sender_seq;
    }
    result.decision = IngestDecision::AcceptEpochAdvance;
    replay_window = ReplayWindow(kReplayWindowSize);
    replay_window.Accept(input.sender_seq);
    return result;
  }

  if (below_floor) {
    result.decision = IngestDecision::AcceptLateFill; // the run begins at the floor: it is past this number
    result.persist_message = true;
    return result;
  }

  if (input.strict_mode) {
    return PlaceInPrivateChat(input);
  }

  if (IsLateFill(input.sync_state, input.sender_seq)) {
    result.decision = IngestDecision::AcceptLateFill;
    result.persist_message = true;
    ApplyPersistedMessage(result.sync_state, input.sender_seq);
    replay_window.Accept(input.sender_seq);
    return result;
  }

  if (input.sender_seq < input.sync_state.contiguous_peer_seq) {
    if (input.authorized_older_backfill && input.sender_seq > input.sync_state.history_floor_seq &&
        (input.sync_state.loaded_min_seq == 0 || input.sender_seq < input.sync_state.loaded_min_seq) &&
        !input.existing_message_id_at_seq) {
      result.decision = IngestDecision::AcceptBackfill;
      result.persist_message = true;
      result.asked_for = true;
      ApplyBackfillMessage(result.sync_state, input.sender_seq);
      return result;
    }
    // Accept rewind/non-contiguous; contiguous advances only on strict increase.
    result.decision = IngestDecision::AcceptBackfill;
    result.persist_message = true;
    ApplyRelaxedPersist(result.sync_state, input.sender_seq);
    return result;
  }

  if (input.sync_state.contiguous_peer_seq == 0 && input.sync_state.loaded_max_seq == 0) {
    result.decision = IngestDecision::AcceptBootstrap;
    result.persist_message = true;
    ApplyPersistedMessage(result.sync_state, input.sender_seq);
    replay_window.Accept(input.sender_seq);
    return result;
  }

  if (input.sender_seq == input.sync_state.contiguous_peer_seq + 1) {
    result.decision = IngestDecision::AcceptContiguous;
    result.persist_message = true;
    replay_window.Accept(input.sender_seq);
    ApplyPersistedMessage(result.sync_state, input.sender_seq);
    // A fill closes the gap up to whatever already arrived after it.
    if (replay_window.LastContiguous() > result.sync_state.contiguous_peer_seq) {
      ApplyContiguousAdvance(result.sync_state, replay_window.LastContiguous());
      if (result.sync_state.phase == PeerSyncPhase::Gap &&
          result.sync_state.contiguous_peer_seq >= result.sync_state.loaded_max_seq) {
        result.sync_state.phase = PeerSyncPhase::Ok;
      }
    }
    return result;
  }

  if (input.sender_seq == 1 && input.sync_state.contiguous_peer_seq > 0) {
    // Peer restart-looking seq=1 — accept without latching compromised.
    result.decision = IngestDecision::AcceptBackfill;
    result.persist_message = true;
    ApplyRelaxedPersist(result.sync_state, input.sender_seq);
    return result;
  }

  if (input.sender_seq > input.sync_state.contiguous_peer_seq + 1) {
    if (replay_window.Accept(input.sender_seq)) {
      result.decision = IngestDecision::AcceptGap;
      result.persist_message = true;
      result.sync_state.phase = PeerSyncPhase::Gap;
      if (input.sender_seq > result.sync_state.loaded_max_seq) {
        result.sync_state.loaded_max_seq = input.sender_seq;
      }
      if (result.sync_state.loaded_min_seq == 0 || input.sender_seq < result.sync_state.loaded_min_seq) {
        result.sync_state.loaded_min_seq = input.sender_seq;
      }
      if (replay_window.LastContiguous() > result.sync_state.contiguous_peer_seq) {
        ApplyContiguousAdvance(result.sync_state, replay_window.LastContiguous());
        // The tail moved up to what the window holds in order; the gap is over only if nothing above it is missing.
        if (result.sync_state.contiguous_peer_seq >= result.sync_state.loaded_max_seq) {
          result.sync_state.phase = PeerSyncPhase::Ok;
        }
      }
      return result;
    }
    // Gap beyond replay window — still persist; leave Gap for UI repair without pretending the contiguous tail jumped
    // across the hole.
    result.decision = IngestDecision::AcceptGap;
    result.persist_message = true;
    result.sync_state.phase = PeerSyncPhase::Gap;
    if (input.sender_seq > result.sync_state.loaded_max_seq) {
      result.sync_state.loaded_max_seq = input.sender_seq;
    }
    if (result.sync_state.loaded_min_seq == 0 || input.sender_seq < result.sync_state.loaded_min_seq) {
      result.sync_state.loaded_min_seq = input.sender_seq;
    }
    return result;
  }

  result.decision = IngestDecision::HardReject;
  result.reason = "unclassified";
  return result;
}

} // namespace pp::conversation
