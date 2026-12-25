#include "live/hub/LiveMeshNetwork.h"

#include "live/hub/LiveDevice.h"
#include "live/hub/LiveMeshValues.h"
#include "live/hub/LiveRelayCaps.h"
#include "live/transport/LivePathsTransport.h"
#include "live/transport/MonotonicClock.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/LocalNetworkChange.h"
#include "mesh/host/MeshHost.h"
#include "live/transport/LivePaths.h"
#include "mesh/connectivity/MeshMediaRelay.h"
#include "mesh/reach/PeerReachSelect.h"
#include "mesh/reachability/AmpObservedAddrs.h"
#include "mesh/reachability/Reachability.h"
#include "mesh/types/AddressDisclosure.h"

#include "common/runtime/AppRuntime.h"
#include "core/product/MeshConfig.h"
#include "core/types/NetworkChange.h"

#include <map>
#include <mutex>
#include <set>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {

namespace {

/** The connectivities a binding holds now, in this process: each of their hooks has room for one. */
class BoundConnectivities {
public:
  static bool Take(const mesh::MeshConnectivity* connectivity) {
    std::lock_guard lock(Mutex());
    return Set().insert(connectivity).second;
  }
  static void Free(const mesh::MeshConnectivity* connectivity) {
    std::lock_guard lock(Mutex());
    Set().erase(connectivity);
  }

private:
  static std::mutex& Mutex() {
    static std::mutex mutex;
    return mutex;
  }
  static std::set<const mesh::MeshConnectivity*>& Set() {
    static std::set<const mesh::MeshConnectivity*> bound;
    return bound;
  }
};

/** Live's timers with what the host's settings name in their place. */
LivePathTimers TimersOf(const core::PathTimers& set) {
  LivePathTimers timers;
  timers.active_heartbeat = set.active_heartbeat.value_or(timers.active_heartbeat);
  timers.standby_heartbeat = set.standby_heartbeat.value_or(timers.standby_heartbeat);
  timers.active_silence_failover = set.active_silence_failover.value_or(timers.active_silence_failover);
  timers.active_silence_lost = set.active_silence_lost.value_or(timers.active_silence_lost);
  timers.migrate_timeout = set.migrate_timeout.value_or(timers.migrate_timeout);
  return timers;
}

MobilityAttachment AttachmentOf(const NetworkState& state) {
  MobilityAttachment attachment;
  attachment.online = state.online;
  attachment.cellular = state.transport == NetworkTransport::Cellular;
  attachment.expensive = state.expensive;
  return attachment;
}

bool IsWildcardListen(const std::string& multiaddr) {
  return multiaddr.find("/ip4/0.0.0.0/") != std::string::npos || multiaddr.find("/ip6/::/") != std::string::npos;
}

} // namespace

/**
 * Who hears the hooks. The hooks hold this, never the binding, and run a user's function under `mu`: so `Unsubscribe`
 * and `Close`, which take it, return only once no hook is inside one (never a check and then a use).
 */
struct LiveMeshNetwork::Users {
  std::mutex mu;
  bool open = true;                                   // mu
  LiveNetworkUserId next_id = 1;                      // mu
  std::map<LiveNetworkUserId, LiveNetworkUser> users; // mu
  /** What this device was last said to be attached to (none: not told yet), for who subscribes next. */
  std::optional<MobilityAttachment> attachment; // mu

  bool Open() {
    std::lock_guard lock(mu);
    return open;
  }

  void RelayChosen(const std::string& relay) {
    std::lock_guard lock(mu);
    for (const auto& [id, user] : users) {
      if (user.on_relay_chosen) {
        user.on_relay_chosen(relay);
      }
    }
  }

  void PunchRequested(const std::string& target, const std::vector<std::string>& my_addrs,
                      std::function<void(Roe<void>)> done) {
    {
      std::lock_guard lock(mu);
      for (const auto& [id, user] : users) {
        if (user.on_punch_request) {
          user.on_punch_request(target, my_addrs, std::move(done));
          return;
        }
      }
    }
    if (done) {
      done(Error("nobody to exchange punch candidates")); // answered, never dropped: the reach waits for it
    }
  }

  void NetworkChanged(const LiveNetworkChange& change) {
    std::lock_guard lock(mu);
    if (!open) {
      return;
    }
    attachment = change.attachment;
    for (const auto& [id, user] : users) {
      if (user.on_network_change) {
        user.on_network_change(change);
      }
    }
  }

  void Close() {
    std::lock_guard lock(mu);
    open = false;
    users.clear();
    attachment.reset();
  }
};

// --- Making and closing ---------------------------------------------------------------------------------------------

LiveMeshNetwork::LiveMeshNetwork(Deps deps) : deps_(std::move(deps)), users_(std::make_shared<Users>()) {
  redirectLogger("LiveMeshNetwork");
}

std::function<void(LiveMeshNetwork::RelayChosenFn)> LiveMeshNetwork::RelayChosenSlotOf(
    mesh::MeshConnectivity& connectivity) {
  return [&connectivity](RelayChosenFn hook) { connectivity.SetOnRelayChosen(std::move(hook)); };
}

Roe<std::unique_ptr<LiveMeshNetwork>> LiveMeshNetwork::Make(Deps deps) {
  if (!deps.connectivity) {
    return Error("live has no connectivity to bind");
  }
  if (!deps.set_on_relay_chosen) {
    return Error("live needs the relay-chosen function of the connectivity's owner");
  }
  if (!BoundConnectivities::Take(deps.connectivity)) {
    return Error("this connectivity is bound to live already: one binding, shared by every product");
  }
  std::unique_ptr<LiveMeshNetwork> network(new LiveMeshNetwork(std::move(deps)));
  // The hooks hold the users, not the binding: the connectivity outlives it.
  network->deps_.set_on_relay_chosen(
      [users = network->users_](const std::string& relay) { users->RelayChosen(relay); });
  network->deps_.connectivity->SetSignalingPunch(network->PunchHookForTest());
  return network;
}

std::unique_ptr<LiveMeshNetwork> LiveMeshNetwork::Unbound() {
  std::unique_ptr<LiveMeshNetwork> network(new LiveMeshNetwork(Deps{}));
  network->users_->Close();
  return network;
}

LiveMeshNetwork::~LiveMeshNetwork() {
  Close();
}

void LiveMeshNetwork::Close() {
  if (!users_->Open()) {
    return;
  }
  // The slots first: once empty, no new hook starts (setting one waits for the mesh's lane, so the users' lock must not
  // be held here). Then the users go, which waits out a hook that was already running.
  deps_.connectivity->SetSignalingPunch({});
  deps_.set_on_relay_chosen({});
  users_->Close();
  BoundConnectivities::Free(deps_.connectivity);
}

bool LiveMeshNetwork::IsOpen() const {
  return users_->Open();
}

mesh::MeshConnectivity* LiveMeshNetwork::Connectivity() const {
  return users_->Open() ? deps_.connectivity : nullptr;
}

mesh::MeshHost* LiveMeshNetwork::Host() const {
  return users_->Open() && deps_.host ? deps_.host() : nullptr;
}

// --- What it tells its users ----------------------------------------------------------------------------------------

Roe<LiveNetworkUserId> LiveMeshNetwork::Subscribe(LiveNetworkUser user) {
  std::lock_guard lock(users_->mu);
  if (!users_->open) {
    return Error("live's network binding is closed");
  }
  if (user.on_punch_request) {
    for (const auto& [id, other] : users_->users) {
      if (other.on_punch_request) {
        return Error("punch requests go to another product already");
      }
    }
  }
  const LiveNetworkUserId id = users_->next_id++;
  const LiveNetworkUser& added = users_->users.emplace(id, std::move(user)).first->second;
  if (users_->attachment && added.on_network_change) {
    added.on_network_change(
        LiveNetworkChange{.attachment = *users_->attachment}); // in order with the changes: one lock
  }
  return id;
}

void LiveMeshNetwork::Unsubscribe(const LiveNetworkUserId id) {
  std::lock_guard lock(users_->mu);
  users_->users.erase(id);
}

void LiveMeshNetwork::OnLocalNetworkChanged(const NetworkState& now, const mesh::LocalNetworkChange* mesh_change) {
  users_->NetworkChanged(LiveNetworkChangeOf(AttachmentOf(now), mesh_change));
}

std::function<void(const std::string&, const std::vector<std::string>&, std::function<void(Roe<void>)>)>
LiveMeshNetwork::PunchHookForTest() const {
  return [users = users_](const std::string& target, const std::vector<std::string>& my_addrs,
                          std::function<void(Roe<void>)> done) {
    users->PunchRequested(target, my_addrs, std::move(done));
  };
}

// --- What the paths run on ------------------------------------------------------------------------------------------

LivePairReachDeps LiveMeshNetwork::PairReach() const {
  LivePairReachDeps reach;
  mesh::MeshConnectivity* connectivity = Connectivity();
  if (!connectivity) {
    return reach;
  }
  reach.dial = connectivity->Dial();
  reach.circuit_reach = connectivity->CircuitReach();
  reach.lane = connectivity->Lane();
  reach.local_listen_addrs = [connectivity]() {
    return connectivity->LocalView()->advertised_listen_multiaddrs; // a published snapshot: any thread
  };
  reach.seed_park_await = [connectivity](std::function<void(bool)> done, const int timeout_ms) {
    connectivity->Rendezvous().EnsureBootstrapSeedParkedAsync(std::move(done), timeout_ms);
  };
  // A handful of reads per connect, on the owner. The dial registry is the one the reach gets: they go together.
  reach.diag_env = [connectivity, dial = reach.dial](const std::string& peer_key) {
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
  return reach;
}

LiveHopRelayDeps LiveMeshNetwork::HopRelay(const LiveDevice& device) const {
  LiveHopRelayDeps deps;
  mesh::MeshConnectivity* connectivity = Connectivity();
  if (!connectivity || !deps_.media_relay) {
    return deps;
  }
  const mesh::MediaRelayReachPorts ports = deps_.media_relay->RelayReachPorts();
  deps.relay = ports.relay;
  deps.dial = ports.dial;
  deps.circuit_reach = ports.service_reach;
  deps.objects_alive = ports.objects_alive;
  deps.objects_snap = ports.objects_snap;
  deps.work = ports.work;

  // What the app knows of the mesh's nodes.
  deps.effective_seeds = deps_.effective_seeds;
  if (!deps.effective_seeds) {
    deps.effective_seeds = [host_of = deps_.host]() {
      mesh::MeshHost* host = host_of ? host_of() : nullptr;
      return host ? host->EffectiveSeeds() : std::vector<mesh::MeshSeed>{};
    };
  }
  deps.list_directory_nodes = deps_.list_directory_nodes;
  deps.list_dht_nodes = deps_.list_dht_nodes;
  deps.node_reputation = deps_.node_reputation;
  deps.seed_dial_ok = deps_.seed_dial_ok;
  // Who serves as a media relay: what a peer said in a session's signalling, else the directory's or the DHT's row (a
  // pick must not wait for an invite's or an answer's caps, V030).
  const auto rows = [](const std::function<std::vector<mesh::MeshDirectoryNode>()>& list) {
    return list ? list() : std::vector<mesh::MeshDirectoryNode>{};
  };
  deps.peer_has_media_relay = [&device, rows, directory = deps_.list_directory_nodes,
                               dht = deps_.list_dht_nodes](const std::string& peer_id) {
    return device.PeerIsMediaRelay(peer_id) || PeerHasMediaRelayInDirectory(peer_id, rows(directory)) ||
           PeerHasMediaRelayInDirectory(peer_id, rows(dht));
  };
  deps.list_media_relay_peers = [&device, rows, directory = deps_.list_directory_nodes, dht = deps_.list_dht_nodes]() {
    return MergeMediaRelayCapablePeerIds(device.MediaRelayPeers(), rows(directory), rows(dht));
  };

  // The app's settings, as they apply on this device (a phone is a client).
  const std::shared_ptr<const MeshConfig> config = Config();
  deps.prefer_contacts = config->prefer_contacts_for_routing;
  deps.trusted_relays_only = config->trusted_relays_only;
  deps.preferred_min_node_version = config->preferred_min_node_version;
  deps.prefer_local_as_hop = MeshRoleOf(*config) == MeshRole::Node && config->capabilities.media_relay &&
                             deps_.media_relay->AmpRelayAvailable();

  // What the mesh saw of its peers.
  deps.reach_held_down = [connectivity](const std::string& peer_id) {
    return mesh::ReachHeldDown(connectivity->ReachFacts(peer_id), mesh::PeerReachRecord::NowMs());
  };
  deps.hop_load = [host_of = deps_.host](const std::string& peer_id) {
    mesh::MeshHost* host = host_of ? host_of() : nullptr;
    return host ? host->PeerLoads().Load(peer_id, mesh::MeshService::MediaRelay, mesh::PeerLoadBook::NowMs())
                : mesh::ServiceLoad::Unknown;
  };
  deps.resolve_remote_listen_by_peer = [connectivity]() { return *connectivity->PeerListenBook(); };
  deps.peer_lan_confirmed = [connectivity](const std::string& peer_id) {
    return connectivity->PeerLanConfirmed(peer_id);
  };

  // Our own addresses, when this device hosts the hop.
  deps.local_advertise_multiaddrs = LocalListenAddrs();
  deps.resolve_local_advertise = [this]() { return LocalListenAddrs(); };
  if (!deps.local_advertise_multiaddrs.empty()) {
    deps.local_listen_multiaddr = deps.local_advertise_multiaddrs.front();
  } else if (mesh::MeshHost* host = Host()) {
    deps.local_listen_multiaddr = host->AmpListenMultiaddr();
  }
  if (IsWildcardListen(deps.local_listen_multiaddr)) {
    deps.local_listen_multiaddr.clear();
  }
  return deps;
}

LiveReachSignaling::NetworkPorts LiveMeshNetwork::ReachPorts() const {
  LiveReachSignaling::NetworkPorts ports;
  ports.prefer_late_reserve = [this](const std::string& relay) {
    if (mesh::MeshConnectivity* connectivity = Connectivity()) {
      connectivity->Rendezvous().PreferLateReserve(relay);
    }
  };
  ports.local_punch_addrs = [this]() {
    mesh::MeshConnectivity* connectivity = Connectivity();
    return connectivity ? connectivity->LocalView()->punch_candidate_addrs : std::vector<std::string>{};
  };
  ports.punch_burst = [this](const std::vector<std::string>& peer_addrs, const int window_ms,
                             std::function<void(Roe<void>)> done) {
    if (mesh::MeshConnectivity* connectivity = Connectivity()) {
      connectivity->SignalingPunchBurstAsync(peer_addrs, window_ms, std::move(done));
    } else if (done) {
      done(Error("amp punch unavailable"));
    }
  };
  return ports;
}

std::unique_ptr<LivePathsTransport> LiveMeshNetwork::MakePairTransport() const {
  mesh::MeshConnectivity* connectivity = Connectivity();
  mesh::MeshHost* host = Host();
  if (!connectivity || !host || !host->IsRunning()) {
    return nullptr;
  }
  // The pair's paths are the live paths on the connectivity's port, timed on a monotonic clock (the Amp
  // clock follows the wall clock); the legs post and time on Amp's lane.
  std::optional<pp::amp::AmpGuest> lane = host->AmpGuest();
  LivePaths::Options options;
  options.timer_clock = &MonotonicClock::Process();
  options.protocol = LivePathsTransport::Protocol(); // the realtime protocol: the mesh names no product protocol (v12)
  options.timers = TimersOf(Config()->path_timers);
  std::shared_ptr<LivePaths> paths = lane ? LivePaths::Create(*connectivity, options) : nullptr;
  if (!paths) {
    log().warning << "pair transport unavailable (the live paths need Amp and a wired connectivity)";
    return nullptr;
  }
  return std::make_unique<LivePathsTransport>(std::move(paths), *lane, MonotonicClock::Process());
}

// --- Answers about this node ----------------------------------------------------------------------------------------

LiveDirectAnswer LiveMeshNetwork::MayReachDirectly(const std::optional<std::string>& peer) const {
  LiveDirectAnswer answer;
  if (!users_->Open()) {
    return answer; // nothing to judge by any more: our address is not told
  }
  if (!deps_.address_disclosure) {
    answer.allowed = true;
    answer.gated = false;
    return answer;
  }
  const auto policy = deps_.address_disclosure->Snapshot();
  answer.allowed = peer ? policy->AllowsDirect(*peer) : policy->audience == mesh::DirectAudience::Everyone;
  answer.audience = static_cast<int>(policy->audience);
  answer.contacts = policy->contacts.size();
  answer.friendly = policy->friendly.size();
  return answer;
}

bool LiveMeshNetwork::KnowsContact(const std::string& account) const {
  return users_->Open() &&
         (!deps_.address_disclosure || deps_.address_disclosure->Snapshot()->contacts.contains(account));
}

std::vector<std::string> LiveMeshNetwork::LocalListenAddrs() const {
  mesh::MeshConnectivity* connectivity = Connectivity();
  if (!connectivity) {
    return {};
  }
  const auto view = connectivity->LocalView();
  if (!view->amp_up || view->amp_listen_multiaddr.empty()) {
    return {};
  }
  std::vector<std::string> addrs = view->advertised_listen_multiaddrs;
  if (addrs.empty()) {
    addrs.push_back(view->amp_listen_multiaddr);
  }
  // A peer once dialed our 169.254.x link-local address first: never tell an address the peer cannot dial (link-local,
  // wildcard, loopback).
  std::erase_if(addrs, [](const std::string& addr) { return !mesh::IsUsableAdpListen(addr); });
  return mesh::RankAmpDialMultiaddrs(std::move(addrs));
}

std::string LiveMeshNetwork::LocalPeerId() const {
  mesh::MeshConnectivity* connectivity = Connectivity();
  return connectivity ? connectivity->LocalView()->local_peer_id : std::string{};
}

std::vector<std::string> LiveMeshNetwork::ParkedRelays() const {
  mesh::MeshConnectivity* connectivity = Connectivity();
  return connectivity ? connectivity->LocalView()->parked_relays : std::vector<std::string>{};
}

bool LiveMeshNetwork::ServesMediaRelay() const {
  mesh::MeshConnectivity* connectivity = Connectivity();
  if (!connectivity) {
    return false;
  }
  // A durable node only: a phone that listens for a while never says it is a relay (V030).
  const auto view = connectivity->LocalView();
  const auto config = Config();
  return MeshRoleOf(*config) == MeshRole::Node && config->capabilities.media_relay && view->amp_up &&
         view->media_relay_started;
}

std::shared_ptr<const MeshConfig> LiveMeshNetwork::Config() const {
  auto config = users_->Open() && deps_.mesh_config ? deps_.mesh_config() : nullptr;
  return config ? config : std::make_shared<const MeshConfig>();
}

// --- Requests -------------------------------------------------------------------------------------------------------

void LiveMeshNetwork::WarmSeeds() const {
  if (mesh::MeshConnectivity* connectivity = Connectivity()) {
    connectivity->Rendezvous().WarmBootstrapSeedSessions();
  }
}

void LiveMeshNetwork::ReserveOnSeeds() const {
  if (mesh::MeshConnectivity* connectivity = Connectivity()) {
    connectivity->Rendezvous().ReserveOnBootstrapSeeds();
  }
}

void LiveMeshNetwork::AwaitSeedParked(const int timeout_ms, std::function<void(bool)> done) const {
  if (mesh::MeshConnectivity* connectivity = Connectivity()) {
    connectivity->Rendezvous().EnsureBootstrapSeedParkedAsync(std::move(done), timeout_ms);
  } else {
    done(false);
  }
}

void LiveMeshNetwork::RegisterPeerListen(const std::string& key, const std::vector<std::string>& addrs,
                                         std::function<void(const std::string& peer_id)> learned) const {
  mesh::MeshConnectivity* connectivity = Connectivity();
  if (!connectivity) {
    return;
  }
  if (!learned) {
    connectivity->RegisterPeerListenMultiaddrs(key, addrs);
    return;
  }
  connectivity->RegisterPeerListenMultiaddrs(key, addrs, [learned = std::move(learned)](const std::string& peer_id) {
    if (!peer_id.empty()) {
      learned(peer_id);
    }
  });
}

void LiveMeshNetwork::AbortCircuitRequests() const {
  if (mesh::MeshHost* host = Host()) {
    host->AbortInflightCircuitRequests();
  }
}

void LiveMeshNetwork::DetachRelayClient() const {
  if (!users_->Open() || !deps_.media_relay) {
    return;
  }
  if (mesh::IMediaRelayClient* relay = deps_.media_relay->RelayClient()) {
    relay->Detach();
  }
}

void LiveMeshNetwork::BindTestPath(mesh::IDialRegistry* dial, mesh::ICircuitHopReach* circuit_reach,
                                   mesh::IMediaRelayClient* relay) {
  mesh::MeshConnectivity* connectivity = Connectivity();
  if (!connectivity) {
    return;
  }
  if (!test_lane_) {
    test_lane_ = AppRuntime::MakeLaneForTesting(); // stands in for the mesh's io lane; Manual runtimes drain it
  }
  connectivity->BindTestPath(dial, circuit_reach, test_lane_);
  if (deps_.media_relay) {
    deps_.media_relay->BindTestRelay(relay);
  }
}

} // namespace pp::live
