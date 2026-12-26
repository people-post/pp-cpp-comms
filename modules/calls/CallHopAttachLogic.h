#pragma once

#include "live/types/MediaRelayStream.h"

#include "calls/CallTypes.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * Pure hop SoftMigrate / SFU-attach helpers (fan-out shape, attach-wait poll, hop-hint).
 * CallHopPath owns IO + posting.
 */

// --- Fan-out ---

/**
 * Shape CallSfuAttach for fan-out after the picker finished AcceptAndAttach.
 * Clears quote_id — hop quotes are single-use; peers must RequestQuote themselves.
 */
CallSfuAttachDetail BuildSfuAttachFanout(const CallSfuAttachDetail& after_local_attach);

// --- Attach-wait ---

/** Default attach-wait budget (must outlast multi-hop quote/attach IO). */
inline constexpr int64_t kSfuAttachWaitDefaultMs = 45000;
/**
 * An attach wait that is over while a take is still in flight goes on for this long, and is looked at again; this often at
 * most: then it is over like any other, whatever the take does.
 */
inline constexpr int64_t kSfuAttachWaitAgainMs = 5000;
inline constexpr int kSfuAttachWaitAgainMax = 6;

/**
 * S5e 6d: how long a member whose seat is lost waits for its probes of the owner and another member. A device not
 * reached by then counts as unreachable: a live one answers within seconds (the reach races the relay circuit), and a
 * dead owner's reach would run its whole dial and circuit budgets (40-75 s in the comms lab's C8) before giving up.
 */
inline constexpr int64_t kOwnerProbeBudgetMs = 15000;

enum class SfuAttachWaitPollResult {
  Idle = 0,
  /** It goes on (LiveRelayPath::ExtendAttachWait). */
  Waiting = 1,
  ClearAttached = 2,
  ClearAsP2p = 3,
  TimeoutLeave = 4,
};

struct SfuAttachWaitPollInput {
  bool wait_active = false;
  /** SoftMigrate / AttachLocal still running: no TimeoutLeave until kSfuAttachWaitAgainMax. */
  bool soft_migrate_in_flight = false;
  /** How often the wait went on already (LiveRelayPath::AttachWaitExtensions). */
  int went_on = 0;
  bool sfu_attached_for_call = false;
  size_t joined_count = 0;
  /** Active 1:1 P2P for this call_id (not SFU). */
  bool media_active_mesh_for_call = false;
};

/**
 * What becomes of the attach wait when its time is over (V021 / V025).
 * While soft_migrate_in_flight it goes on (a leave would wipe the chrome mid-migrate), kSfuAttachWaitAgainMax times.
 */
SfuAttachWaitPollResult PollSfuAttachWait(const SfuAttachWaitPollInput& in);

// --- Hop hint (guest prefs → owner re-pick) ---

/** Max hop PeerIds a guest may suggest after SFU attach failure (V029). */
inline constexpr size_t kMaxGuestHopPreferences = 5;

enum class HopHintOwnerAction {
  /** Intersection non-empty — SoftMigrate with preferred hop first. */
  RePick = 0,
  /** No shared durable hop — refuse / eject guest. */
  RefuseGuest = 1,
};

struct HopHintOwnerDecision {
  HopHintOwnerAction action = HopHintOwnerAction::RefuseGuest;
  /** PeerId to try first when action == RePick. */
  std::string preferred_hop_peer_id;
};

/**
 * Owner reaction to guest CallSfuAttachFailed preferences (V029).
 * Picks the first guest preference that appears in owner_ranked_dialable (excluding failed_hop).
 * Empty intersection → RefuseGuest.
 */
HopHintOwnerDecision DecideHopHintOwnerAction(const std::vector<std::string>& guest_preferred_peer_ids,
                                              const std::vector<std::string>& owner_ranked_dialable_peer_ids,
                                              const std::string& failed_hop_peer_id);

/**
 * Truncate + dedupe guest prefs for wire (stable order, skip empty / failed hop).
 */
std::vector<std::string> CapGuestHopPreferences(std::vector<std::string> preferred,
                                                const std::string& failed_hop_peer_id,
                                                size_t max_prefs = kMaxGuestHopPreferences);

} // namespace pp::calls
