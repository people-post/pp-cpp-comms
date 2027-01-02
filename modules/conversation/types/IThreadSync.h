#pragma once

#include "common/Error.h"
#include "delivery/types/SyncStateTypes.h"
#include "conversation/types/IThreadKeyState.h"
#include "conversation/types/ThreadRecordTypes.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

class IThreadSync : public IThreadKeyState {
public:
  ~IThreadSync() override = default;

  // IThreadKeyState: GetThreadChatTarget (IThreadStore's, from the catalog), CancelOldEpochPending,
  // AdoptChatTargetEpoch, BumpLocalChatTargetEpoch; and delivery's IChatTargets under it: AllocateSenderSeq,
  // GetChatTargetSessionEpoch.

  virtual Roe<std::vector<ThreadMessage>> GetMessagesBySeqRange(const std::string& thread_id,
                                                                const SeqRangeQuery& query) const = 0;
  /**
   * How far the numbers are held one after another from `query.min_sender_seq` (1 when it has none) on, and no further
   * than `query.max_sender_seq`: the last of them, or the one before the first when that is not held. The rows are those
   * GetMessagesBySeqRange gives; `query`'s limit and order are not read.
   *
   * A private chat asks it with each message while some are missing, over all it holds of the peer: a store answers it
   * from its numbers, reading no message. Here it is answered by reading the messages, a page after another.
   * testing/HeldInTurnConformance.h has the cases.
   */
  virtual Roe<uint64_t> LastHeldInTurn(const std::string& thread_id, const SeqRangeQuery& query) const;
  /**
   * The receive state of the peer's numbering at `session_epoch` — of one of its devices with `sender_device`.
   *
   * In a private chat (ThreadChannel::E2e) `history_floor_seq` is the chat target's: one per peer and epoch, whichever
   * device wrote. ClearMessages and DeleteThread raise it to the highest number seen of the peer (the floor there was,
   * the state's, and every row's) and leave the rest of the state as a chat's with nothing read. Within an epoch it is
   * never lowered, and it is answered also in a chat opened again after a delete, before anything is read there. What
   * is numbered at or below it is not taken again. Any other chat has the floor its state was given.
   *
   * A new epoch of the target begins at 0: a message of the epoch left is refused by its epoch. Another key at the same
   * epoch (IPeerSessionStore::Save) leaves it as it is: the peer's numbers go on, and what it still holds of before it
   * may send again under that key. testing/ClearedFloorConformance.h has the cases.
   */
  virtual Roe<PeerSyncState> GetPeerSyncState(const std::string& thread_id, uint32_t session_epoch,
                                              const std::string& sender_device = {}) const = 0;
  /** Stores `state`. In a private chat a floor above the target's raises that, and one below it is passed over. */
  virtual Roe<void> SetPeerSyncState(const std::string& thread_id, uint32_t session_epoch, const PeerSyncState& state,
                                     const std::string& sender_device = {}) = 0;
  virtual Roe<ThreadMessage> AppendMessageWithPassiveEpochAdopt(const ThreadMessage& message,
                                                                uint32_t old_session_epoch, uint32_t new_session_epoch,
                                                                const PeerSyncState& new_sync_state) = 0;
  virtual Roe<void> ReconcileOutbox() = 0;
  virtual Roe<std::vector<std::pair<std::string, std::string>>> ListPendingOutbox() const = 0;
  /**
   * Takes away a message of ours that never went out, when the user sends it again as a new one: only a row this device
   * sent (`kLocalSelfContactId`), meant for the wire, still pending or failed — with its "did not go out" lines
   * (`send-failure-<id>`, `-group`) and its outbox record. Nothing is left in its place and nothing is sent. false, and
   * nothing removed, for any other row (delivered, received, someone else's, unknown).
   */
  virtual Roe<bool> RemoveUnsentMessage(const std::string& thread_id, const std::string& message_id) = 0;
};

} // namespace pp::conversation
