#pragma once

#include "live/hub/LiveHopPlan.h"
#include "core/people/IContactBook.h"
#include "core/people/MeshHopPolicy.h"
#include "live/hub/LiveHopRelayDeps.h"

#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The media hops this device could use, ranked (contacts ∪ directory ∪ DHT ∪ seeds, escalating, V030
 * media_relay ads, dialable), and what the ranking needs about the call's peers: the hop scope their
 * listen addrs imply (V035) and whether one is LAN-confirmed. Reads the topology's relay deps
 * (non-owning; rebound on SetMediaRelayDeps). Calls owner.
 */
class LiveHopRanking {
public:
  explicit LiveHopRanking(const IContactBook& contacts) : contacts_(contacts) {}

  void SetMediaRelayDeps(const LiveHopRelayDeps* deps) { deps_ = deps; }

  std::vector<mesh::MeshHopCandidate> Ranked() const;
  /** A hop we could move to now (or we host one). */
  bool HasCandidates() const;
  /** The ranked hops this device can dial now, best first, by peer id. */
  std::vector<std::string> DialableHopIds() const;
  /** `hop_peer_id` can be dialled, or has an address to dial. */
  bool CanReach(const std::string& hop_peer_id) const;
  /** `peer_id` is on this device's LAN (V035: seen there, not only by its address). */
  bool OnOurLan(const std::string& peer_id) const;
  /** A dialable multiaddr for `hop_peer_id` (ranked candidates, then the dial registry); empty if none. */
  std::string HopMultiaddr(const std::string& hop_peer_id) const;

  /** Our advertised listen addrs (live, else configured, else the listen addr). */
  std::vector<std::string> LocalAdvertiseMas() const;
  /** The first of them, with `/p2p/<local_peer_id>` when it lacks one. */
  std::string LocalAdvertiseMa(const std::string& local_peer_id) const;
  /** The hop scope these remotes' listen addrs imply (unknown → Wide). */
  LiveHopScope ScopeForPeers(const std::vector<std::string>& remote_identities) const;
  /** One of these remotes (or a PeerId in its listen addrs) is LAN-confirmed. */
  bool LanConfirmedForPeers(const std::vector<std::string>& remote_identities) const;
  /** Our mesh PeerId from the relay client; empty without one. */
  std::string LocalPeerId() const;

private:
  void FillDialInfo(std::vector<mesh::MeshHopCandidate>& ranked, bool published_ma_is_dialable) const;

  const IContactBook& contacts_;
  const LiveHopRelayDeps* deps_ = nullptr;
};

} // namespace pp::live
