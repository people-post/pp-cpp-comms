#pragma once

#include "mesh/types/MeshHopTypes.h"
#include "mesh/types/RelayScope.h"
#include "mesh/types/ServiceLoad.h"

#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/** Which relay suits a session: the media hop ranking LiveHopRanking orders its candidates by (DG007, DG010). */

/**
 * A hop's residual capacity from the level it said for group calls: open 1, unsaid 0.9 (an older node, or not asked
 * lately), busy 0.4, full or draining 0 — ranking drops those, they would refuse a new call.
 */
double ResidualCapacityForLoad(mesh::ServiceLoad load);

/**
 * Escalate scope bands (link→site→social→org), rank within each via RankMediaHops.
 * `local_listen_multiaddr` enables same-/24 link boost among eligible contacts only.
 * `consumer_scopes` defaults to short-term mask (no public).
 */
std::vector<mesh::MeshHopCandidate> RankMediaHopsEscalating(
    std::vector<mesh::MeshHopCandidate> candidates, bool prefer_contacts,
    const std::string& local_listen_multiaddr = {}, mesh::RelayScopeMask consumer_scopes = mesh::kRelayScopeShortTerm);

/** Drop hop whose peer_id equals `local_peer_id` (never dial self as media_relay). */
std::vector<mesh::MeshHopCandidate> ExcludeSelfHop(std::vector<mesh::MeshHopCandidate> candidates,
                                                   const std::string& local_peer_id);

// RankMediaHopsEscalating's inner parts, here for their tests.

/**
 * Media hop rank: filter → score over contacts ∪ seeds only.
 * Drops Other affinity, undialable, and recently_failed below quality floor.
 * Higher score first. Affinity is a bonus; residual capacity matters.
 * When `prefer_contacts` is false, OrgSeed outranks Contact at equal capacity (seeds first).
 */
std::vector<mesh::MeshHopCandidate> RankMediaHops(std::vector<mesh::MeshHopCandidate> candidates,
                                                  bool prefer_contacts = true);

/** Scope tags for a candidate (eligible closed-set peers only). */
mesh::RelayScopeMask CandidateRelayScopes(const mesh::MeshHopCandidate& candidate,
                                          const std::string& local_listen_multiaddr = {});

} // namespace pp::live
