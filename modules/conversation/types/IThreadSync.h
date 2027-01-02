#pragma once

#include "common/Error.h"
#include "delivery/types/SyncStateTypes.h"
#include "conversation/types/IThreadKeyState.h"
#include "conversation/types/ThreadRecordTypes.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** What a store kept of one number at or below a private chat's floor (IThreadSync::GetRemovedAtSeq). */
struct RemovedAtSeq {
  /** Nothing is known of what was held there: no message is taken at it. */
  bool closed = true;
  /** RemovedMessageDigest of the message removed there; none: no message of the peer was removed at that number. */
  std::optional<uint64_t> digest;
};

/**
 * The digest a store keeps of a removed message's id: the first eight bytes of its SHA-256, the first the highest. A
 * store keeps all 64 bits: half of them have the highest one set.
 */
uint64_t RemovedMessageDigest(std::string_view message_id);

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
   * was removed at or below it is not taken again (GetRemovedAtSeq). Any other chat has the floor its state was given.
   *
   * A new epoch of the target begins at 0: a message of the epoch left is refused by its epoch. Another key at the same
   * epoch (IPeerSessionStore::Save) leaves it as it is: the peer's numbers go on, and what it still holds of before it
   * may send again under that key. testing/ClearedFloorConformance.h has the cases.
   */
  virtual Roe<PeerSyncState> GetPeerSyncState(const std::string& thread_id, uint32_t session_epoch,
                                              const std::string& sender_device = {}) const = 0;
  /**
   * What is kept of the peer's number `sender_seq`, at or below a private chat's floor at `session_epoch`. With the
   * floor, ClearMessages and DeleteThread keep the digest of each message of the peer they remove that is of the chat
   * target's epoch and has a number: the number and RemovedMessageDigest of its id, nothing of its text. One already
   * kept at a number stays. They stay as long as the floor does, also in a chat opened again after a delete, and go
   * with it when the target's epoch moves. A private chat has one run of the peer's numbers in an epoch, whichever of
   * its devices wrote (its rows name no device): the target, the epoch and the number name what is kept.
   *
   * Closed, with no digest: a number above the floor, another epoch than the target's, a chat that is not private, and
   * every number up to a floor that did not come from a clear or a delete which kept digests (SetPeerSyncState raised
   * it, or it is from before the store kept any). A store that keeps none: always.
   * testing/ClearedFloorConformance.h has the cases.
   */
  virtual Roe<RemovedAtSeq> GetRemovedAtSeq(const std::string& thread_id, uint32_t session_epoch,
                                            uint64_t sender_seq) const {
    (void)thread_id;
    (void)session_epoch;
    (void)sender_seq;
    return RemovedAtSeq{};
  }
  /**
   * Stores `state`. In a private chat a floor above the target's raises that and closes the numbers up to it
   * (GetRemovedAtSeq), and one below it is passed over.
   */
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
