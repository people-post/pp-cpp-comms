#pragma once

#include <optional>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The relay a group session is planned on before it has media (V050; calls-through-live CT001): live's hop service
 * chooses it, the product carries it (calls: in its invite and its session record).
 */
struct LivePlannedHop {
  std::string peer_id;
  std::string multiaddr;
};

/** What a participant's quote probes found while it was being invited (V050), told back with its answer. */
struct LiveHopReport {
  std::optional<bool> planned_hop_ok;
  /** Hops (PeerIds) it reached (a relay quote ok), the planned one included when ok. */
  std::vector<std::string> reachable_hops;
  /** Hops it tried and could not reach. A hop still being probed is in neither list (unknown). */
  std::vector<std::string> unreachable_hops;
};

/** How far apart a session's participants are, read from their listen addresses (V035): it bounds the hop. */
enum class LiveHopScope {
  Link = 0,
  Site = 1,
  Wide = 2,
};

} // namespace pp::live
