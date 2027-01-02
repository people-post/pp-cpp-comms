#pragma once

#include "crypto/ReplayWindow.h"
#include "delivery/types/SyncStateTypes.h"

#include <cstdint>
#include <optional>
#include <string>
#include "conversation/types/Names.h"

namespace pp::conversation {

/** Replay protection per (thread, epoch, sender): pp-cpp-crypto's. */
using ::pp::crypto::ReplayWindow;

enum class IngestDecision {
  BenignDuplicate,
  SilentDiscard,
  AcceptContiguous,
  AcceptBootstrap,
  AcceptLateFill,
  AcceptBackfill,
  AcceptEpochAdvance,
  AcceptGap,
  SoftCompromised,
  HardReject,
  /** A control-lane message applied by its family (nothing stored; not part of any stream). */
  AcceptControl,
};

struct IngestClassifierInput {
  uint64_t sender_seq = 0;
  uint32_t session_epoch = 1;
  std::string message_id;
  PeerSyncState sync_state;
  uint32_t chat_target_epoch = 1;
  bool strict_mode = true;
  std::optional<std::string> existing_message_id_at_seq;
  bool has_message_id = false;
  /** A private chat's number at or below the floor that may still be judged: what was removed there is known. */
  bool below_floor_open = false;
  /** With it: another message than this one was removed at this number. */
  bool another_removed_at_seq = false;
  /** Authorized older-history fetch below contiguous tail. */
  bool authorized_older_backfill = false;
};

struct IngestClassifierResult {
  IngestDecision decision = IngestDecision::HardReject;
  PeerSyncState sync_state;
  bool persist_message = false;
  /** Older history this device asked for: below everything it held of the numbering. */
  bool asked_for = false;
  /**
   * In a private chat, numbers are missing now that nothing said were before this message: between it and the newest
   * seen, or between it and the oldest held. False for one among messages already missing, and for the next after the
   * newest.
   */
  bool opens_gap = false;
  /** Why, when the message is not kept (for the receive log): a fixed string, never empty then. */
  const char* reason = "";
};

/**
 * Ingest classifier — authoritative over ReplayWindow.
 *
 * In a private chat (`strict_mode`) the rows and ids held say what came before, and no window is used. Two different
 * messages at one number of an epoch mark the chat; nothing else does. A number past the next one leaves a gap, and so
 * does one below everything held that was not asked for and does not join on to it: the run goes back to it. A number
 * of the run that holds no row is a late message. After a clear the run begins at the floor, and below it the same
 * holds: what was removed there counts as held. The first message of an epoch the peer moved to leaves a gap before it
 * when it is not number 1.
 */
class E2eIngestClassifier {
public:
  static IngestClassifierResult Classify(const IngestClassifierInput& input, ReplayWindow& replay_window);

  static void ApplyContiguousAdvance(PeerSyncState& state, const uint64_t sender_seq);
  static void ApplyPersistedMessage(PeerSyncState& state, const uint64_t sender_seq);
  static void ApplyBackfillMessage(PeerSyncState& state, const uint64_t sender_seq);
};

} // namespace pp::conversation
