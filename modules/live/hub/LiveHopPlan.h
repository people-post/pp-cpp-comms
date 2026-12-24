#pragma once

#include "mesh/types/MeshHopTypes.h"
#include "live/LiveHopTypes.h"

#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * A group call's hop: durable relays (org seeds, directory and DHT nodes) before contacts' nodes, each part in its
 * order. A hop's upload grows with the square of the members, which a home node runs out of first; a contact's node
 * stays a fallback.
 */
std::vector<mesh::MeshHopCandidate> DurableRelaysFirst(std::vector<mesh::MeshHopCandidate> hops);

/**
 * Infer call hop scope from local advertise MAs vs each remote peer's listen MAs.
 * Empty remotes map → Wide (fail closed). Any remote with empty listen list → Wide.
 *
 * Note: same RFC1918 /24 across remotes is only a *candidate* Link — PreferLocal still
 * requires lan_reachability_confirmed (coincidental 192.168.1.0/24 on different LANs).
 */
LiveHopScope InferHopScope(const std::vector<std::string>& local_mas,
                           const std::unordered_map<std::string, std::vector<std::string>>& remote_mas_by_peer);

/**
 * Scope-aware SoftMigrate hop order (V035).
 * PreferLocal only for confirmed Link (not Site; not unconfirmed same-/24).
 * Wide / Site → org/directory public MAs first. PreferLocal on Wide only when
 * local_advertise_ma is publicly dialable (public /ip4 or global /ip6).
 */
std::vector<mesh::MeshHopCandidate> SelectMediaHop(std::vector<mesh::MeshHopCandidate> ranked, LiveHopScope scope,
                                                   const std::string& local_peer_id, bool prefer_local_as_hop,
                                                   const std::string& local_advertise_ma,
                                                   bool lan_reachability_confirmed = false);

/** `hop_peer_id` moved to the front of `ranked` when it is listed (order otherwise kept). */
std::vector<mesh::MeshHopCandidate> PreferNamedHopFirst(std::vector<mesh::MeshHopCandidate> ranked,
                                                        const std::string& hop_peer_id);

/**
 * V050: the hop planned from the invite list at StartCall goes first. Invitees were told about it,
 * so it stays a candidate (from its stored multiaddr) even when the listing no longer has it.
 */
std::vector<mesh::MeshHopCandidate> PlannedHopFirst(std::vector<mesh::MeshHopCandidate> ranked,
                                                    const LivePlannedHop& planned);

/**
 * PreferLocal eligibility (V035).
 * - Link + private advertise → only when lan_reachability_confirmed
 * - Site → never PreferLocal (different private subnets cannot dial PreferLocal MA)
 * - Wide → only when advertise MA is publicly dialable (public /ip4 or global /ip6)
 */
bool PreferLocalAllowedForScope(LiveHopScope scope, bool prefer_local_as_hop, const std::string& local_advertise_ma,
                                bool lan_reachability_confirmed = false);

/** True when local advertise includes a publicly dialable IPv4 or global IPv6 host. */
bool LocalAdvertiseHasPublicIpv4(const std::vector<std::string>& local_mas);

/** A hop address only its own network can dial (a private IPv4 host). */
bool IsPrivateHopMa(const std::string& hop_multiaddr);

/**
 * Guest: may dial a private hop MA only when same /24 as local private advertise
 * and local is not also advertising a public IPv4 (WAN node must not dial PreferLocal LAN).
 */
bool GuestMayDialPrivateHopMa(const std::string& hop_multiaddr, const std::vector<std::string>& local_mas);

/** V050 gt4: the hop a group forms on when the third participant joins. */
enum class GroupHopAtJoin {
  /** Nobody reported the planned hop unreachable (or there is no plan): migrate onto it. */
  UsePlanned = 0,
  /** Someone cannot reach the planned hop; `hop` is one nobody reported unreachable — the one adjustment. */
  UseAlternative = 1,
  /**
   * No other hop to try (each out of someone's reach, or nobody's to dial): keep the planned hop and refuse the joiner
   * (no migration now).
   */
  RefuseJoiner = 2,
};

struct GroupHopJoinInput {
  std::string planned_hop;
  /** The initiator's hop ranking (best first) — alternatives are tried in this order. */
  std::vector<std::string> ranked_hops;
  /** Those of them the initiator can dial now. */
  std::vector<std::string> dialable_hops;
  /** Accept reports of the joined remotes, the joiner included (identity → report). */
  std::map<std::string, LiveHopReport> reports;
};

struct GroupHopJoinDecision {
  GroupHopAtJoin action = GroupHopAtJoin::UsePlanned;
  std::string hop;
};

/**
 * V050: what an invitee reports with its accept — the hops its probes reached and could not, and how
 * the planned hop fared (unknown while its quote is still in flight). `probes`: hop → reached
 * (none: still probing).
 */
LiveHopReport BuildHopReport(const std::map<std::string, std::optional<bool>>& probes, const std::string& planned_hop);

/**
 * V050: no report rules `hop` out. One in neither of a report's lists is unknown and excludes nothing: an invitee may
 * accept before its probes finish, or never have probed it.
 */
bool NobodyReportedUnreachable(const std::string& hop, const std::map<std::string, LiveHopReport>& reports);
/** V050: whoever reported the planned hop unreachable (the participant the change is for) said it reached `hop`. */
bool ReachedByWhoRefusedThePlan(const std::string& hop, const std::map<std::string, LiveHopReport>& reports);

/**
 * Pure (V050): keep the planned hop unless a report says it is unreachable; then, of the hops nobody ruled out, the
 * first ranked that whoever refused the plan has reached. None: one still unknown to them, which the most others reached
 * or at least the initiator can dial. None of those either: refuse the joiner.
 */
GroupHopJoinDecision DecideGroupHopAtJoin(const GroupHopJoinInput& in);

} // namespace pp::live
