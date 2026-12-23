#include "calls/hub/CallMediaPlane.h"

#include "core/types/MeshConfig.h"
#include "mesh/reach/PeerReachSelect.h"

#include <functional>
#include <memory>
#include <optional>
#include "calls/types/Names.h"

namespace pp::calls {

CallMediaPlane::CallMediaPlane() {
  redirectLogger("CallMediaPlane");
}

CallMediaPlane::~CallMediaPlane() = default; // the transport is the host's

std::shared_ptr<const MeshConfig> CallMediaPlane::mesh_config() const {
  auto cfg = deps_.mesh_config ? deps_.mesh_config() : nullptr;
  return cfg ? cfg : std::make_shared<const MeshConfig>();
}

void CallMediaPlane::SetDeps(CallMediaPlaneDeps deps) {
  deps_ = std::move(deps);
}

void CallMediaPlane::OnMeshStarted() {
  mesh::MeshHost* m = mesh();
  if (!m || !host_) {
    return;
  }
  if (!connectivity_) {
    log().warning << "call-media transport unavailable (no connectivity wired)";
    return;
  }
  if (host_->StartTransport(*m, *connectivity_)) {
    log().info << "call-media transport=live-paths";
  }
}

ILiveTransport* CallMediaPlane::Transport() {
  return host_ ? host_->Transport() : nullptr;
}

void CallMediaPlane::BindTestMediaPath(ILiveTransport* transport) {
  if (host_) {
    host_->BindTestTransport(transport);
  }
}

CallHopPath::MediaRelayDeps CallMediaPlane::BuildMediaRelayDeps() const {
  CallHopPath::MediaRelayDeps deps;
  if (!connectivity_ || !media_relay_) {
    return deps;
  }
  mesh::MeshHost* m = mesh();
  const bool use_amp_relay = media_relay_->AmpRelayAvailable();
  const mesh::MediaRelayAttachPorts ports = media_relay_->RelayAttachPorts();
  deps.relay = ports.relay;
  deps.dial = ports.dial;
  deps.circuit_reach = ports.service_reach;
  deps.objects_alive = ports.objects_alive;
  deps.objects_snap = ports.objects_snap;
  deps.work = ports.work;
  const auto snapshot = mesh_config();
  // The hub's snapshot: normalized by the app and effective on this device (a phone is a client).
  const MeshConfig& mesh_cfg = *snapshot;
  deps.effective_seeds = deps_.effective_seeds;
  if (!deps.effective_seeds) {
    deps.effective_seeds = [host_of = deps_.mesh]() {
      mesh::MeshHost* host = host_of ? host_of() : nullptr;
      return host ? host->EffectiveSeeds() : std::vector<mesh::MeshSeed>{};
    };
  }
  deps.prefer_contacts = mesh_cfg.prefer_contacts_for_routing;
  deps.trusted_relays_only = mesh_cfg.trusted_relays_only;
  deps.list_directory_nodes = deps_.list_directory_nodes;
  deps.node_reputation = deps_.node_reputation;
  deps.preferred_min_node_version = mesh_cfg.preferred_min_node_version;
  deps.list_dht_nodes = deps_.list_dht_nodes;
  deps.seed_dial_ok = deps_.seed_dial_ok;
  deps.reach_held_down = [connectivity = connectivity_](const std::string& peer_id) {
    return mesh::ReachHeldDown(connectivity->ReachFacts(peer_id), mesh::PeerReachRecord::NowMs());
  };
  deps.hop_load = [mesh = deps_.mesh](const std::string& peer_id) {
    mesh::MeshHost* host = mesh ? mesh() : nullptr;
    return host ? host->PeerLoads().Load(peer_id, mesh::MeshService::MediaRelay, mesh::PeerLoadBook::NowMs())
                : mesh::ServiceLoad::Unknown;
  };
  deps.prefer_local_as_hop =
      MeshRoleOf(*snapshot) == MeshRole::Node && mesh_cfg.capabilities.media_relay && use_amp_relay;
  const std::vector<std::string> advertised =
      deps_.local_listen_multiaddrs ? deps_.local_listen_multiaddrs() : std::vector<std::string>{};
  if (!advertised.empty()) {
    deps.local_listen_multiaddr = advertised.front();
  } else if (m && !m->AmpListenMultiaddr().empty()) {
    deps.local_listen_multiaddr = m->AmpListenMultiaddr();
  }
  deps.local_advertise_multiaddrs = advertised;
  deps.resolve_local_advertise = deps_.local_listen_multiaddrs;
  deps.peer_has_media_relay = deps_.peer_has_media_relay;
  deps.list_media_relay_peers = deps_.list_media_relay_peers;
  mesh::MeshConnectivity* connectivity = connectivity_;
  deps.resolve_remote_listen_by_peer = [connectivity]() { return *connectivity->PeerListenBook(); };
  deps.peer_lan_confirmed = [connectivity](const std::string& peer_id) {
    return connectivity->PeerLanConfirmed(peer_id);
  };
  if (deps.local_listen_multiaddr.find("/ip4/0.0.0.0/") != std::string::npos ||
      deps.local_listen_multiaddr.find("/ip6/::/") != std::string::npos) {
    deps.local_listen_multiaddr.clear();
  }
  return deps;
}

CallDirectPathDeps CallMediaPlane::DirectPathDeps() {
  CallDirectPathDeps deps;
  deps.transport = Transport();
  if (!connectivity_) {
    return deps;
  }
  deps.reach.dial = connectivity_->Dial();
  deps.reach.circuit_reach = connectivity_->CircuitReach();
  deps.reach.lane = connectivity_->Lane();
  deps.reach.local_listen_addrs = [connectivity = connectivity_]() {
    return connectivity->LocalView()->advertised_listen_multiaddrs; // a published snapshot: any thread
  };
  // The connect sequence's Diag lines (a handful of reads per call, on the calls owner). The dial registry
  // is the one handed to the reach: the stack detaches this probe where it detaches the reach.
  deps.reach.diag_env = [connectivity = connectivity_, dial = deps.reach.dial](const std::string& peer_key) {
    LiveConnectEnv env;
    env.local = CountAddrs(connectivity->LocalView()->advertised_listen_multiaddrs);
    const int64_t now_ms = mesh::PeerReachRecord::NowMs();
    for (const mesh::MeshHopCandidate& hop : connectivity->HopPolicy()->Rendezvous()) {
      ++env.relays_surface;
      if (dial && dial->IsConnected(hop.peer_id)) {
        ++env.relays_connected;
      } else if (mesh::ReachHeldDown(connectivity->ReachFacts(hop.peer_id), now_ms)) {
        ++env.relays_held_down;
      }
    }
    const mesh::PeerReachFacts peer = connectivity->ReachFacts(peer_key);
    env.peer_state = peer.state;
    env.peer_fail = peer.last_failure;
    env.peer_fails_in_row = peer.fails_in_row;
    if (dial) {
      if (const auto preferred = dial->PreferredMultiaddr(peer_key)) {
        env.peer_pref_family = AddrFamily(*preferred);
      }
    }
    return env;
  };
  mesh::CircuitRendezvousCoordinator* rendezvous = &connectivity_->Rendezvous();
  deps.seed_warm = [rendezvous]() { rendezvous->WarmBootstrapSeedSessions(); };
  deps.seed_reserve = [rendezvous]() { rendezvous->ReserveOnBootstrapSeeds(); };
  deps.reach.seed_park_await = [rendezvous](std::function<void(bool)> done, int timeout_ms) {
    rendezvous->EnsureBootstrapSeedParkedAsync(std::move(done), timeout_ms);
  };
  return deps;
}

void CallMediaPlane::StopTransport() {
  if (host_) {
    host_->StopTransport();
  }
}

void CallMediaPlane::FinishMeshStop() {
  if (host_) {
    host_->ReleaseTransport();
  }
}

void CallMediaPlane::DetachRelayClient() {
  if (mesh::IMediaRelayClient* relay = media_relay_ ? media_relay_->RelayClient() : nullptr) {
    relay->Detach();
  }
}

void CallMediaPlane::DetachTransport() {
  if (host_) {
    host_->DetachTransport();
  }
}

void CallMediaPlane::Clear() {
  if (host_) {
    host_->ReleaseTransport();
    host_->BindTestTransport(nullptr);
  }
}

void CallMediaPlane::RegisterCallPeerListenMultiaddrs(const std::string& identity,
                                                      const std::vector<std::string>& multiaddrs) {
  if (!connectivity_) {
    return;
  }
  if (identity.rfind("account:", 0) != 0 || !deps_.note_mesh_peer_id_for_relay) {
    connectivity_->RegisterPeerListenMultiaddrs(identity, multiaddrs);
    return;
  }
  // Registered on the connectivity owner; the note takes the account → PeerId to the calls owner.
  connectivity_->RegisterPeerListenMultiaddrs(
      identity, multiaddrs, [identity, note = deps_.note_mesh_peer_id_for_relay](const std::string& peer_id) {
        if (!peer_id.empty()) {
          note(identity, peer_id);
        }
      });
}

} // namespace pp::calls
