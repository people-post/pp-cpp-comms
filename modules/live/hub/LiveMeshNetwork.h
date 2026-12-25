#pragma once

#include "live/LiveNetworkChange.h"
#include "live/hub/LiveHopRelayDeps.h"
#include "live/hub/LivePairReachDeps.h"
#include "live/hub/LiveReachSignaling.h"

#include "common/Error.h"
#include "common/Module.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::core {
struct MeshConfig;
struct NetworkState;
} // namespace pp::core

namespace pp::mesh {
class AddressDisclosureGate;
class MeshConnectivity;
class MeshHost;
class MeshMediaRelay;
struct LocalNetworkChange;
} // namespace pp::mesh

namespace pp::live {

class LiveDevice;
class LivePathsTransport;

/**
 * What a product hears from the network (`LiveMeshNetwork::Subscribe`). Each function is called on the thread the news
 * comes on (the mesh's lane, the app's), under the binding's lock: it only posts to the product's owner — it never
 * waits, and never calls the binding back. An empty one: the product does not take that news.
 */
struct LiveNetworkUser {
  /** Circuit reach chose `relay` (H011: told to the session's peer). */
  std::function<void(const std::string& relay)> on_relay_chosen;
  /** The mesh ran out of introducers: punch toward `target` over the product's own signalling (H012); `done` once. */
  std::function<void(const std::string& target_peer_id, const std::vector<std::string>& my_addrs,
                     std::function<void(Roe<void>)> done)>
      on_punch_request;
  /** This device's network changed. */
  std::function<void(const LiveNetworkChange& change)> on_network_change;
};
using LiveNetworkUserId = uint64_t;

/** Whether a direct path to a peer may be used, and what it was judged on (for the asker's log). */
struct LiveDirectAnswer {
  bool allowed = false;
  /** A disclosure gate judged it (none: anyone may learn our address). */
  bool gated = true;
  int audience = -1;
  size_t contacts = 0;
  size_t friendly = 0;
};

/**
 * Live on this node's mesh (calls-through-live CT003; composition): the one object that wires them. It builds what the
 * pair and relay paths run on, holds the connectivity's two hooks for every product on live, and answers what live asks
 * of the network. Whoever owns the mesh makes it from the mesh's objects and lends it to each product.
 *
 * - **One per connectivity, in every build.** Each hook holds one function, and a second set replaces the first
 *   without a word; so `Make` fails while another binding holds the same connectivity. A second product subscribes.
 * - **The owner's order.** Every product on live stops, then `Close`, then the mesh's objects go. One per profile: a new
 *   one may be made on the same connectivity once this one is closed.
 * - **After `Close`** each question has an empty answer, no direct path is allowed, and each request fails: a product
 *   that still asks reaches no mesh object. What it handed out before (`PairReach`, `HopRelay`,
 *   and `ReachPorts`, which holds the binding itself) must have been let go.
 *
 * Threading: `Make`, `Close` and `BindTestPath` on a product's owner or the app's threads, never the mesh's lane (they
 * set the connectivity's hooks and wait for it). The questions are safe from any thread before `Close`: they read
 * published snapshots. The deps are built on the asking product's owner, between the mesh's rewires.
 */
class LiveMeshNetwork : public Module {
public:
  using RelayChosenFn = std::function<void(const std::string& relay_peer_id)>;

  /** The mesh's objects and what the app knows of its nodes. Each object outlives the binding. */
  struct Deps {
    mesh::MeshConnectivity* connectivity = nullptr;
    /** The media relay client; null: no hop for a session. */
    mesh::MeshMediaRelay* media_relay = nullptr;
    /** The host now: it is rebuilt at each mesh start, so it is asked for each time (null: not running). */
    std::function<mesh::MeshHost*()> host;
    /**
     * Hear which relay circuit reach chose, through the owner of the connectivity's one slot (empty: stop hearing).
     * Required: the binding never takes the slot itself, so it cannot replace the owner's.
     */
    std::function<void(RelayChosenFn hook)> set_on_relay_chosen;
    /** Who may learn our address (privacy). Null: anyone. */
    const mesh::AddressDisclosureGate* address_disclosure = nullptr;
    /** The app's mesh config as last published. */
    std::function<std::shared_ptr<const MeshConfig>()> mesh_config;
    /** The org directory's nodes, and those the DHT found. */
    std::function<std::vector<mesh::MeshDirectoryNode>()> list_directory_nodes;
    std::function<std::vector<mesh::MeshDirectoryNode>()> list_dht_nodes;
    /** This profile's verdicts on mesh nodes. */
    std::function<std::shared_ptr<mesh::MeshNodeReputation>()> node_reputation;
    /** The effective seeds; null: the host's. */
    std::function<std::vector<mesh::MeshSeed>()> effective_seeds;
    /** False: the seeds are not reachable now, and no hop. Null: they are. */
    std::function<bool()> seed_dial_ok;
  };

  /**
   * `set_on_relay_chosen` for an owner with no use of its own for the connectivity's slot (a bench, a probe): the
   * binding's hook takes it.
   */
  static std::function<void(RelayChosenFn hook)> RelayChosenSlotOf(mesh::MeshConnectivity& connectivity);

  /**
   * Bind live to the mesh. An error, in every build: no connectivity, no `set_on_relay_chosen`, or a connectivity
   * another binding holds.
   */
  static Roe<std::unique_ptr<LiveMeshNetwork>> Make(Deps deps);
  /** A binding to no mesh: as a closed one. */
  static std::unique_ptr<LiveMeshNetwork> Unbound();
  /** Closes, when `Close` was not called. */
  ~LiveMeshNetwork() override;
  LiveMeshNetwork(const LiveMeshNetwork&) = delete;
  LiveMeshNetwork& operator=(const LiveMeshNetwork&) = delete;

  /**
   * Both hooks undone (the relay-chosen one through its owner's function), every user dropped, the connectivity free
   * for a new binding. A hook running now is waited out; none reaches a user after. Again: nothing.
   */
  void Close();
  bool IsOpen() const;

  // --- What it tells its users ------------------------------------------------------------------
  /**
   * Hear the network's news until `Unsubscribe`. First, inside this call and when the binding was told one, what this
   * device is attached to now, as a change the mesh made nothing of. Refused when closed, and for a second user that
   * takes punch requests: a request has one answer.
   */
  Roe<LiveNetworkUserId> Subscribe(LiveNetworkUser user);
  /** None of this user's functions runs once this returns. */
  void Unsubscribe(LiveNetworkUserId id);
  /**
   * This device's network changed: the app calls it right after its own `MeshHost::OnLocalNetworkChanged`, with the same
   * change, so what the users read when they react is the mesh as that call left it. The two calls go together: with
   * only the mesh's made, live's paths recover by their own liveness, later. `mesh_change` null: the mesh made nothing
   * of it (not running, or the baseline), and only the attachment is news.
   *
   * The binding keeps the last attachment for whoever subscribes later, so the app may watch the network from any time
   * after `Make`. A new binding knows none: an app that watches on across bindings tells it the current state once.
   */
  void OnLocalNetworkChanged(const NetworkState& now, const mesh::LocalNetworkChange* mesh_change);

  // --- What the paths run on --------------------------------------------------------------------
  /** What a pair reaches through now (rebuilt after each rewire of the mesh). */
  LivePairReachDeps PairReach() const;
  /**
   * What the hop service ranks and attaches through now; `device` holds who said it is a media relay, and outlives it.
   * Empty: no relay client.
   */
  LiveHopRelayDeps HopRelay(const LiveDevice& device) const;
  /** The network side of live's reach signals: the punch burst, our candidates, the late reserve's preference. */
  LiveReachSignaling::NetworkPorts ReachPorts() const;
  /**
   * The pair transport on the live paths, not started, on the timers the host's settings name (MeshConfig::path_timers)
   * and live's own for the rest; null: the mesh is not running, or has no Amp.
   */
  std::unique_ptr<LivePathsTransport> MakePairTransport() const;

  // --- Answers about this node (any thread) -----------------------------------------------------
  /** May a direct path to `peer` be used (it learns our address)? None: a peer not known yet — only if anyone may. */
  LiveDirectAnswer MayReachDirectly(const std::optional<std::string>& peer) const;
  /** `account` is among the contacts the disclosure gate knows (no gate: nothing to judge by, so yes). */
  bool KnowsContact(const std::string& account) const;
  /** Our addresses to tell a peer: dialable ones only, best first; empty while Amp is down. */
  std::vector<std::string> LocalListenAddrs() const;
  std::string LocalPeerId() const;
  /** The relays this node is parked on (H013). */
  std::vector<std::string> ParkedRelays() const;
  /** This node serves as a media relay: a node by role and settings, its relay running (V030). */
  bool ServesMediaRelay() const;
  /** The app's mesh config (defaults when none is wired). */
  std::shared_ptr<const MeshConfig> Config() const;

  // --- Requests ---------------------------------------------------------------------------------
  /** Connect to the bootstrap seeds, ahead of a session that will need one. */
  void WarmSeeds() const;
  /** Take a reservation on the bootstrap seeds, so a peer can reach this node by circuit. */
  void ReserveOnSeeds() const;
  /** `done` once a seed is connected, or at the deadline (false); on the mesh's thread, or inline. */
  void AwaitSeedParked(int timeout_ms, std::function<void(bool parked)> done) const;
  /** Know `key` (an account or a peer id) under these addresses; `learned` gets the peer id they name, if any. */
  void RegisterPeerListen(const std::string& key, const std::vector<std::string>& addrs,
                          std::function<void(const std::string& peer_id)> learned = {}) const;
  /** Shutdown: end every circuit request in flight, and close the relay client's session. */
  void AbortCircuitRequests() const;
  void DetachRelayClient() const;

  /**
   * Tests: stand in for the mesh's dial registry, circuit reach and relay client (not owned; null: none), reach running
   * on a lane of its own. The product rebinds its paths after it.
   */
  void BindTestPath(mesh::IDialRegistry* dial, mesh::ICircuitHopReach* circuit_reach,
                    mesh::IMediaRelayClient* relay = nullptr);
  /** Tests: the punch hook as the connectivity holds it; it may be kept past `Close`. */
  std::function<void(const std::string&, const std::vector<std::string>&, std::function<void(Roe<void>)>)>
  PunchHookForTest() const;

private:
  struct Users;

  explicit LiveMeshNetwork(Deps deps);
  /** The connectivity while open; null after. */
  mesh::MeshConnectivity* Connectivity() const;
  mesh::MeshHost* Host() const;

  Deps deps_;
  /** Shared with the hooks, which may outlive this. */
  std::shared_ptr<Users> users_;
  std::shared_ptr<pp::SerialExecutor> test_lane_;
};

} // namespace pp::live
