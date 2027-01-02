#include "conversation/ThreadTimelineIngest.h"

#include "delivery/types/MessagingLimits.h"

#include <algorithm>
#include <cstdlib>
#include "conversation/types/Names.h"

namespace pp::conversation {

namespace thread_timeline {

void CloseRefusedSeq(PeerSyncState& state, const uint64_t seq) {
  if (std::find(state.empty_closed_seqs.begin(), state.empty_closed_seqs.end(), seq) == state.empty_closed_seqs.end()) {
    state.empty_closed_seqs.push_back(seq);
  }
}

bool AdvanceContiguous(PeerSyncState& state, const std::function<bool(uint64_t)>& stored) {
  bool changed = false;
  const auto closed = [&state](const uint64_t seq) {
    return std::find(state.empty_closed_seqs.begin(), state.empty_closed_seqs.end(), seq) !=
           state.empty_closed_seqs.end();
  };
  // A seq closed as empty (a refused message's) counts as held: the tail moves past it.
  while (state.contiguous_peer_seq < state.loaded_max_seq &&
         (stored(state.contiguous_peer_seq + 1) || closed(state.contiguous_peer_seq + 1))) {
    ++state.contiguous_peer_seq;
    changed = true;
  }
  if (state.phase == PeerSyncPhase::Gap && state.contiguous_peer_seq == state.loaded_max_seq) {
    state.phase = PeerSyncPhase::Ok;
    changed = true;
  }
  return changed;
}

void AdvanceThroughHeld(PeerSyncState& state, const HeldInTurn& held) {
  if (state.contiguous_peer_seq < state.loaded_max_seq) {
    state.contiguous_peer_seq =
        std::max(state.contiguous_peer_seq, held(state.contiguous_peer_seq + 1, state.loaded_max_seq));
  }
  state.phase = state.contiguous_peer_seq < state.loaded_max_seq ? PeerSyncPhase::Gap : PeerSyncPhase::Ok;
}

} // namespace thread_timeline

ThreadTimelineIngest::ThreadTimelineIngest(IThreadStore& store) : store_(store) {
  redirectLogger("ThreadTimelineIngest");
}

std::optional<ThreadTimelineIngest::DirectStart> ThreadTimelineIngest::DirectSyncState(
    const TimelineCopy& copy, const bool new_thread, const bool device_copy,
    const std::optional<uint32_t> epoch_before) const {
  DirectStart start;
  start.chat_target_epoch = copy.session_epoch;
  if (new_thread) {
    start.sync_state = DefaultPeerSyncState();
  } else if (device_copy) {
    // The device pair's numbering: its own receive state, from scratch for a pair new to us.
    start.chat_target_epoch = epoch_before.value_or(copy.session_epoch);
    auto loaded_sync_state = store_.GetPeerSyncState(copy.thread_id, copy.session_epoch, copy.numbering);
    start.sync_state = loaded_sync_state ? *loaded_sync_state : DefaultPeerSyncState();
  } else {
    auto loaded_epoch = store_.GetChatTargetSessionEpoch(copy.thread_id);
    if (!loaded_epoch) {
      log().info << "refuse message_id=" << copy.message_id << ": chat target epoch unreadable";
      return std::nullopt;
    }
    start.chat_target_epoch = epoch_before.value_or(*loaded_epoch);

    auto loaded_sync_state = store_.GetPeerSyncState(copy.thread_id, copy.session_epoch, copy.numbering);
    if (loaded_sync_state) {
      start.sync_state = *loaded_sync_state;
    } else if (!copy.numbering.empty()) {
      start.sync_state = DefaultPeerSyncState(); // a sending device's account copies, new to us
    } else if (copy.session_epoch > start.chat_target_epoch) {
      start.sync_state = DefaultPeerSyncState(); // the peer moved the pair to an epoch nothing is held in yet
    } else {
      log().info << "refuse message_id=" << copy.message_id << " epoch=" << copy.session_epoch << ": no sync state ("
                 << loaded_sync_state.error().message << ")";
      return std::nullopt;
    }
  }
  return start;
}

PeerSyncState ThreadTimelineIngest::GroupSyncState(const TimelineCopy& copy) const {
  PeerSyncState sync_state = DefaultPeerSyncState();
  if (auto loaded = store_.GetPeerSyncState(copy.thread_id, copy.session_epoch, copy.numbering)) {
    sync_state = *loaded;
  }
  return sync_state;
}

IngestClassifierResult ThreadTimelineIngest::Classify(const TimelineCopy& copy, const PeerSyncState& sync_state,
                                                      const uint32_t chat_target_epoch,
                                                      const bool authorized_older_backfill) {
  IngestClassifierInput classifier_input;
  classifier_input.sender_seq = copy.sender_seq;
  classifier_input.session_epoch = copy.session_epoch;
  classifier_input.message_id = copy.message_id;
  classifier_input.sync_state = sync_state;
  classifier_input.chat_target_epoch = chat_target_epoch;
  classifier_input.strict_mode = copy.private_chat;
  classifier_input.authorized_older_backfill = authorized_older_backfill;
  auto stored = store_.HasMessageId(copy.thread_id, copy.message_id); // the caller's check came before this turn
  classifier_input.has_message_id = stored && *stored;
  classifier_input.existing_message_id_at_seq =
      FindMessageIdAtSeq(copy.thread_id, copy.session_epoch, copy.seq_owner, copy.sender_seq, copy.numbering);
  if (copy.private_chat && copy.sender_seq <= sync_state.history_floor_seq) {
    const auto removed = store_.GetRemovedAtSeq(copy.thread_id, copy.session_epoch, copy.sender_seq);
    classifier_input.below_floor_open = removed && !removed->closed;
    if (classifier_input.below_floor_open && removed->digest) {
      const bool this_one = *removed->digest == RemovedMessageDigest(copy.message_id);
      classifier_input.has_message_id = classifier_input.has_message_id || this_one;
      classifier_input.another_removed_at_seq = !this_one;
    }
  }

  auto& replay_window = ReplayWindowFor(copy.thread_id, copy.session_epoch, ReplayOwner(copy));
  return E2eIngestClassifier::Classify(classifier_input, replay_window);
}

void ThreadTimelineIngest::LatchCompromised(const TimelineCopy& copy, const IngestClassifierResult& classified) {
  PeerSyncState compromised_state = classified.sync_state;
  compromised_state.phase = PeerSyncPhase::Compromised;
  (void)store_.SetPeerSyncState(copy.thread_id, copy.session_epoch, compromised_state, copy.numbering);
}

void ThreadTimelineIngest::ConsumeRefusedSeq(const TimelineCopy& copy, const IngestClassifierResult& classified) {
  if (copy.thread_id.empty() || (classified.decision == IngestDecision::AcceptEpochAdvance && !copy.private_chat)) {
    return; // the next message at the new epoch advances it; nothing waits on this seq
  }
  PeerSyncState state = classified.sync_state;
  if (copy.private_chat) {
    const bool went_back =
        classified.decision == IngestDecision::AcceptGap && state.contiguous_peer_seq == copy.sender_seq;
    if (went_back || classified.decision == IngestDecision::AcceptLateFill) {
      return; // the run went past this number before: nothing waits on it
    }
    thread_timeline::AdvanceThroughHeld(state,
                                        HeldOf(copy.thread_id, copy.session_epoch, copy.seq_owner, copy.numbering));
  } else {
    thread_timeline::CloseRefusedSeq(state, copy.sender_seq);
  }
  if (auto kept = store_.SetPeerSyncState(copy.thread_id, copy.session_epoch, state, copy.numbering); !kept) {
    log().warning << "refused message_id=" << copy.message_id << ": seq not consumed: " << kept.error().message;
    return;
  }
  log().info << "refused message_id=" << copy.message_id << " seq=" << copy.sender_seq << " consumed";
}

bool ThreadTimelineIngest::CommitEpochAdopt(const TimelineCopy& copy, const ThreadMessage& persisted,
                                            const uint32_t old_epoch, const IngestClassifierResult& classified) {
  if (!store_.AppendMessageWithPassiveEpochAdopt(persisted, old_epoch, copy.session_epoch, classified.sync_state)) {
    ForgetWindow(copy);
    return false;
  }
  replay_windows_.erase(ReplayKey{copy.thread_id, old_epoch, ReplayOwner(copy)});
  return true;
}

std::optional<std::string> ThreadTimelineIngest::NextInNumbering(const TimelineCopy& copy,
                                                                 const ThreadMessage& persisted,
                                                                 const IngestClassifierResult& classified) const {
  if (classified.sync_state.loaded_max_seq <= copy.sender_seq) {
    return std::nullopt; // the usual case: nothing after it is held
  }
  SeqRangeQuery query;
  query.session_epoch = copy.session_epoch;
  query.seq_owner_contact_id = copy.seq_owner;
  query.sender_device = copy.numbering;
  query.min_sender_seq = copy.sender_seq + 1;
  query.limit = 1;
  const auto later = store_.GetMessagesBySeqRange(copy.thread_id, query);
  // Two times of one writer: a message written after the one numbered higher is new, from a device that began its
  // numbering again, and not one that was missed.
  if (!later || later->empty() || persisted.timestamp > later->front().timestamp) {
    return std::nullopt;
  }
  if (!classified.asked_for && !MovesOnlyWhatJustCame(persisted, later->front())) {
    return std::nullopt;
  }
  return later->front().id;
}

bool ThreadTimelineIngest::MovesOnlyWhatJustCame(const ThreadMessage& persisted, const ThreadMessage& next) const {
  const auto newest = store_.GetMessagesPage(persisted.thread_id, std::nullopt, kMostRowsMoved);
  if (!newest || persisted.received_at <= 0) {
    return false;
  }
  for (auto row = newest->rbegin(); row != newest->rend(); ++row) {
    if (row->display_order < next.display_order) {
      return true;
    }
    // A row of ours has our own time; one of a peer's from before `received_at` was kept came long ago.
    const int64_t came =
        row->sender_contact_id == kLocalSelfContactId && row->received_at == 0 ? row->timestamp : row->received_at;
    if (std::abs(persisted.received_at - came) > kFillMs) {
      return false;
    }
  }
  return newest->size() < kMostRowsMoved; // the whole chat just came; else the place is further back than it may be
}

Filed ThreadTimelineIngest::Commit(const TimelineCopy& copy, const ThreadMessage& persisted,
                                   const IngestClassifierResult& classified,
                                   const std::optional<uint32_t> advanced_from) {
  const std::optional<std::string> next = NextInNumbering(copy, persisted, classified);
  if (!(next ? store_.InsertMessageBefore(persisted, *next) : store_.AppendMessage(persisted))) {
    ForgetWindow(copy);
    return Filed::No;
  }
  PeerSyncState state = classified.sync_state;
  if (copy.private_chat) {
    if (classified.decision != IngestDecision::AcceptEpochAdvance) {
      thread_timeline::AdvanceThroughHeld(state,
                                          HeldOf(copy.thread_id, copy.session_epoch, copy.seq_owner, copy.numbering));
    }
  } else if (state.phase == PeerSyncPhase::Gap) {
    // The run goes on through what was stored past it, also before a restart: the replay window knows only its own time.
    (void)thread_timeline::AdvanceContiguous(state, [&](const uint64_t seq) {
      return FindMessageIdAtSeq(copy.thread_id, copy.session_epoch, copy.seq_owner, seq, copy.numbering).has_value();
    });
  }
  (void)store_.SetPeerSyncState(copy.thread_id, copy.session_epoch, state, copy.numbering);
  if (advanced_from && classified.decision == IngestDecision::AcceptEpochAdvance) {
    replay_windows_.erase(ReplayKey{copy.thread_id, *advanced_from, ReplayOwner(copy)});
  }
  return next ? Filed::InPlace : Filed::Newest;
}

void ThreadTimelineIngest::CloseNewerSeq(const TimelineCopy& copy) {
  if (FindMessageIdAtSeq(copy.thread_id, copy.session_epoch, copy.seq_owner, copy.sender_seq, copy.numbering)) {
    return;
  }
  PeerSyncState state = DefaultPeerSyncState();
  if (auto loaded = store_.GetPeerSyncState(copy.thread_id, copy.session_epoch, copy.numbering)) {
    state = *loaded;
  }
  if (copy.sender_seq <= state.history_floor_seq || copy.sender_seq > kMaxSenderSeq) {
    return;
  }
  if (copy.private_chat) {
    const uint64_t run = std::max(state.contiguous_peer_seq, state.history_floor_seq);
    const bool nothing_seen = run == 0 && state.loaded_max_seq == 0;
    if (nothing_seen || copy.sender_seq != run + 1 || state.phase == PeerSyncPhase::Compromised) {
      return;
    }
    state.contiguous_peer_seq = copy.sender_seq;
    state.loaded_min_seq = state.loaded_min_seq == 0 ? copy.sender_seq : state.loaded_min_seq;
    state.loaded_max_seq = std::max(state.loaded_max_seq, copy.sender_seq);
    thread_timeline::AdvanceThroughHeld(state,
                                        HeldOf(copy.thread_id, copy.session_epoch, copy.seq_owner, copy.numbering));
    if (auto kept = store_.SetPeerSyncState(copy.thread_id, copy.session_epoch, state, copy.numbering); !kept) {
      log().warning << "newer envelope message_id=" << copy.message_id << ": seq not closed: " << kept.error().message;
    }
    return;
  }
  const bool fresh = state.contiguous_peer_seq == 0 && state.loaded_max_seq == 0;
  thread_timeline::CloseRefusedSeq(state, copy.sender_seq);
  if (copy.sender_seq > state.loaded_max_seq) {
    state.loaded_max_seq = copy.sender_seq;
  }
  if (state.loaded_min_seq == 0 || copy.sender_seq < state.loaded_min_seq) {
    state.loaded_min_seq = copy.sender_seq;
  }
  if (fresh) {
    state.contiguous_peer_seq = copy.sender_seq; // the first seen starts the numbering, as a bootstrap does
  } else if (copy.sender_seq > state.contiguous_peer_seq + 1) {
    state.phase = PeerSyncPhase::Gap; // the seqs before it are real messages still to come
  }
  // The tail moves through it and whatever was held after it: the thread leaves Gap, no repair asks again.
  (void)thread_timeline::AdvanceContiguous(state, [&](const uint64_t seq) {
    return FindMessageIdAtSeq(copy.thread_id, copy.session_epoch, copy.seq_owner, seq, copy.numbering).has_value();
  });
  if (auto kept = store_.SetPeerSyncState(copy.thread_id, copy.session_epoch, state, copy.numbering); !kept) {
    log().warning << "newer envelope message_id=" << copy.message_id << ": seq not closed: " << kept.error().message;
  }
}

Roe<void> ThreadTimelineIngest::UpdateSyncState(const std::string& thread_id, const uint32_t session_epoch,
                                                const std::function<bool(PeerSyncState&)>& update) {
  const std::unique_lock<std::mutex> turn = Turn();
  auto state = store_.GetPeerSyncState(thread_id, session_epoch);
  if (!state) {
    return state.error();
  }
  if (!update(*state)) {
    return {};
  }
  return store_.SetPeerSyncState(thread_id, session_epoch, *state);
}

Roe<bool> ThreadTimelineIngest::CloseBetween(const std::string& thread_id, const uint32_t session_epoch,
                                             const std::string& seq_owner, const uint64_t below, const uint64_t above) {
  bool moved = false;
  auto kept = UpdateSyncState(thread_id, session_epoch, [&](PeerSyncState& state) {
    const uint64_t run = std::max(state.contiguous_peer_seq, state.history_floor_seq);
    if (state.phase == PeerSyncPhase::Compromised || (run == 0 && state.loaded_max_seq == 0) || run < below ||
        run + 1 >= above) {
      return false;
    }
    state.contiguous_peer_seq = above - 1;
    state.loaded_max_seq = std::max(state.loaded_max_seq, state.contiguous_peer_seq);
    thread_timeline::AdvanceThroughHeld(state, HeldOf(thread_id, session_epoch, seq_owner, {}));
    moved = true;
    return true;
  });
  if (!kept) {
    return kept.error();
  }
  return moved;
}

Roe<void> ThreadTimelineIngest::EndGap(const std::string& thread_id, const uint32_t session_epoch) {
  return UpdateSyncState(thread_id, session_epoch, [](PeerSyncState& state) {
    if (state.phase != PeerSyncPhase::Gap) {
      return false;
    }
    state.contiguous_peer_seq = std::max(state.contiguous_peer_seq, state.loaded_max_seq);
    state.phase = PeerSyncPhase::Ok;
    return true;
  });
}

thread_timeline::HeldInTurn ThreadTimelineIngest::HeldOf(const std::string& thread_id, const uint32_t session_epoch,
                                                         const std::string& seq_owner,
                                                         const std::string& sender_device) const {
  return [this, thread_id, session_epoch, seq_owner, sender_device](const uint64_t first, const uint64_t last) {
    SeqRangeQuery query;
    query.session_epoch = session_epoch;
    query.seq_owner_contact_id = seq_owner;
    query.sender_device = sender_device;
    query.min_sender_seq = first;
    query.max_sender_seq = last;
    return store_.LastHeldInTurn(thread_id, query).valueOr(first - 1);
  };
}

std::optional<std::string> ThreadTimelineIngest::FindMessageIdAtSeq(const std::string& thread_id,
                                                                    const uint32_t session_epoch,
                                                                    const std::string& seq_owner_contact_id,
                                                                    const uint64_t sender_seq,
                                                                    const std::string& sender_device) const {
  SeqRangeQuery query;
  query.session_epoch = session_epoch;
  query.seq_owner_contact_id = seq_owner_contact_id;
  query.sender_device = sender_device;
  query.min_sender_seq = sender_seq;
  query.max_sender_seq = sender_seq;
  query.limit = 1;
  auto rows = store_.GetMessagesBySeqRange(thread_id, query);
  if (!rows || rows->empty()) {
    return std::nullopt;
  }
  return rows->front().id;
}

void ThreadTimelineIngest::ForgetWindow(const TimelineCopy& copy) {
  // The window took the copy's seq when it was classified and cannot give one back: it goes, and the next copy's
  // starts again from the stored tail (CatchUpTo), as after a restart, so the copy is taken when it comes again.
  replay_windows_.erase(ReplayKey{copy.thread_id, copy.session_epoch, ReplayOwner(copy)});
}

ReplayWindow& ThreadTimelineIngest::ReplayWindowFor(const std::string& thread_id, const uint32_t session_epoch,
                                                    const std::string& sender) {
  const ReplayKey key{thread_id, session_epoch, sender};
  return replay_windows_[key];
}

} // namespace pp::conversation
