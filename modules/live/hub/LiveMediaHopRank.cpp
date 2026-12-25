#include "live/hub/LiveMediaHopRank.h"

#include "mesh/types/MeshHopDial.h"

#include <algorithm>
#include <unordered_set>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {
namespace {

double MediaHopScore(const mesh::MeshHopCandidate& c, bool prefer_contacts) {
  double score = c.residual_capacity * 100.0;
  if (prefer_contacts) {
    if (c.affinity == mesh::MeshHopAffinity::Contact) {
      score += 25.0;
    } else if (c.affinity == mesh::MeshHopAffinity::DirectoryNode ||
               c.affinity == mesh::MeshHopAffinity::DhtDiscovered || c.affinity == mesh::MeshHopAffinity::OrgSeed) {
      score += 10.0;
    }
  } else {
    if (c.affinity == mesh::MeshHopAffinity::OrgSeed || c.affinity == mesh::MeshHopAffinity::DirectoryNode) {
      score += 25.0;
    } else if (c.affinity == mesh::MeshHopAffinity::DhtDiscovered) {
      score += 15.0;
    } else if (c.affinity == mesh::MeshHopAffinity::Contact) {
      score += 10.0;
    }
  }
  if (c.dialable) {
    score += 5.0;
  }
  return score;
}

const mesh::RelayScope kEscalateOrder[] = {mesh::RelayScope::Link, mesh::RelayScope::Site, mesh::RelayScope::Social,
                                           mesh::RelayScope::Org, mesh::RelayScope::Public};

} // namespace

double ResidualCapacityForLoad(const mesh::ServiceLoad load) {
  switch (load) {
    case mesh::ServiceLoad::Open:
      return 1.0;
    case mesh::ServiceLoad::Busy:
      return 0.4;
    case mesh::ServiceLoad::Full:
    case mesh::ServiceLoad::Draining:
      return 0.0;
    case mesh::ServiceLoad::Unknown:
      break;
  }
  return 0.9;
}

mesh::RelayScopeMask CandidateRelayScopes(const mesh::MeshHopCandidate& candidate,
                                          const std::string& local_listen_multiaddr) {
  mesh::RelayScopeMask mask = 0;
  if (candidate.affinity == mesh::MeshHopAffinity::OrgSeed ||
      candidate.affinity == mesh::MeshHopAffinity::DirectoryNode) {
    return static_cast<mesh::RelayScopeMask>(mesh::RelayScope::Org);
  }
  if (candidate.affinity == mesh::MeshHopAffinity::DhtDiscovered) {
    // Found through the DHT: a stranger — offered only to consumers that take Public hops.
    return static_cast<mesh::RelayScopeMask>(mesh::RelayScope::Public);
  }
  if (candidate.affinity != mesh::MeshHopAffinity::Contact) {
    return mask;
  }
  mask = static_cast<mesh::RelayScopeMask>(mesh::RelayScope::Social);
  if (candidate.multiaddr.empty()) {
    return mask;
  }
  if (mesh::MultiaddrHasPrivateIpv4Host(candidate.multiaddr)) {
    mask |= static_cast<mesh::RelayScopeMask>(mesh::RelayScope::Site);
  }
  if (!local_listen_multiaddr.empty() && mesh::IsSameIpv4Subnet24(candidate.multiaddr, local_listen_multiaddr)) {
    mask |= static_cast<mesh::RelayScopeMask>(mesh::RelayScope::Link);
  }
  return mask;
}

std::vector<mesh::MeshHopCandidate> RankMediaHops(std::vector<mesh::MeshHopCandidate> candidates,
                                                  bool prefer_contacts) {
  std::vector<mesh::MeshHopCandidate> filtered;
  filtered.reserve(candidates.size());
  for (mesh::MeshHopCandidate& c : candidates) {
    if (c.affinity == mesh::MeshHopAffinity::Other) {
      continue;
    }
    if (!c.dialable || c.recently_failed) {
      continue;
    }
    if (c.residual_capacity <= 0.0) {
      continue;
    }
    filtered.push_back(std::move(c));
  }
  std::stable_sort(filtered.begin(), filtered.end(),
                   [prefer_contacts](const mesh::MeshHopCandidate& a, const mesh::MeshHopCandidate& b) {
                     return MediaHopScore(a, prefer_contacts) > MediaHopScore(b, prefer_contacts);
                   });
  return filtered;
}

std::vector<mesh::MeshHopCandidate> RankMediaHopsEscalating(std::vector<mesh::MeshHopCandidate> candidates,
                                                            bool prefer_contacts,
                                                            const std::string& local_listen_multiaddr,
                                                            mesh::RelayScopeMask consumer_scopes) {
  std::vector<mesh::MeshHopCandidate> result;
  std::unordered_set<std::string> picked;
  for (mesh::RelayScope band : kEscalateOrder) {
    if (!mesh::RelayScopeMaskHas(consumer_scopes, band)) {
      continue;
    }
    std::vector<mesh::MeshHopCandidate> band_candidates;
    band_candidates.reserve(candidates.size());
    for (const mesh::MeshHopCandidate& c : candidates) {
      if (picked.count(c.peer_id) > 0) {
        continue;
      }
      const mesh::RelayScopeMask scopes = CandidateRelayScopes(c, local_listen_multiaddr);
      if (!mesh::RelayScopeMaskHas(scopes, band)) {
        continue;
      }
      band_candidates.push_back(c);
    }
    for (mesh::MeshHopCandidate& ranked : RankMediaHops(std::move(band_candidates), prefer_contacts)) {
      if (picked.insert(ranked.peer_id).second) {
        result.push_back(std::move(ranked));
      }
    }
  }
  return result;
}

std::vector<mesh::MeshHopCandidate> ExcludeSelfHop(std::vector<mesh::MeshHopCandidate> candidates,
                                                   const std::string& local_peer_id) {
  if (local_peer_id.empty()) {
    return candidates;
  }
  std::erase_if(candidates, [&](const mesh::MeshHopCandidate& c) { return c.peer_id == local_peer_id; });
  return candidates;
}

} // namespace pp::live
