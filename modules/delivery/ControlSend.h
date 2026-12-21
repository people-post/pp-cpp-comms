#pragma once

#include "common/Error.h"
#include "delivery/types/MessageRecordTypes.h"

#include <functional>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {

/** One recipient's message in a control-lane send to many: each is sealed for its own pair. */
/**
 * Told once, when a queued lane record ends: true when it was handed over (the relay took it, or a link carried it),
 * false when it was given up. Not told when the send is refused at once (its Roe says so) or the app stops first.
 */
using LaneHanded = std::function<void(bool handed)>;

struct ControlSend {
  std::string peer_identity;
  ThreadMessage control;
  /** Wake the peer at once, the platform's most urgent push (an incoming call's). Carries our card too. */
  bool urgent = false;
  /** Our account card rides it whatever the peer was sent before: the peer may hold none of our cards. */
  bool with_card = false;
  /**
   * The relay keeps it its full window, not kControlLaneRelayTtlMs: state the peer needs whenever it comes back (a
   * relay grant), not live signaling.
   */
  bool keep = false;
};

/** How one recipient's send went: queued (the outbox has it), or why not (no route, no session). */
struct ControlSendResult {
  std::string peer_identity;
  Roe<void> queued;
};

/** The results of a send to many, in the order of the sends. */
using ControlSendsDone = std::function<void(std::vector<ControlSendResult> results)>;

} // namespace pp::delivery
