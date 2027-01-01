#include "net_binding/MeshRecordsNetwork.h"

#include "net_binding/AmpRelayLinks.h"
#include "net_binding/MeshAudience.h"
#include "peer_rpc/PeerPort.h"
#include "net_binding/PeerAccess.h"
#include "net_binding/PeerTransports.h"

#include "common/runtime/AppRuntime.h"

#include <functional>
#include <mutex>
#include <utility>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

namespace {

class MeshNetwork final : public RecordsNetwork {
public:
  MeshNetwork(mesh::MeshConnectivity& connectivity, const mesh::AddressDisclosureGate* gate, Stores stores)
      : connectivity_(connectivity),
        gate_(gate),
        transports_(stores.threads, stores.identity, stores.signing_keys, stores.sessions) {
    peers_.SetAddressDisclosure(gate_);
  }
  ~MeshNetwork() override = default;
  MeshNetwork(const MeshNetwork&) = delete;
  MeshNetwork& operator=(const MeshNetwork&) = delete;

  void SetPorts(Ports ports) override {
    PeerAccess::Ports reach;
    reach.inbound = std::move(ports.inbound);
    reach.devices_of = std::move(ports.devices_of);
    reach.proven_devices_of = std::move(ports.proven_devices_of);
    peers_.SetPorts(std::move(reach));
    transports_.SetOwnCardAt(std::move(ports.own_card_at));
  }
  void SetProfileDataDir(std::string profile_data_dir) override {
    transports_.SetProfileDataDir(std::move(profile_data_dir));
  }
  void SetContent(std::shared_ptr<CasStore> content) override { transports_.SetContent(std::move(content)); }

  bool Attach(WorkerPost worker_post) override {
    {
      std::lock_guard lock(worker_mu_);
      worker_post_ = worker_post;
    }
    std::unique_ptr<peer_rpc::PeerPorts> node = peer_rpc::MeshPeerPorts(connectivity_);
    if (node && peers_.Node() != node.get()) {
      transports_.Detach(); // they open on the node PeerAccess is about to let go of
    }
    // Delivery's direct chat and account cards first, then messaging's history and blobs on the same node and targets.
    if (!peers_.Attach(node.get(), worker_post)) {
      return false;
    }
    transports_.Attach(*peers_.Node(), peers_.Targets(), std::move(worker_post));
    node_ = std::move(node); // the last node goes after everything moved off it
    return true;
  }
  void Detach() override {
    transports_.Detach(); // they open on PeerAccess's node: before it
    peers_.Detach();
    node_.reset(); // after everything on it
  }
  bool Attached() const override { return peers_.Attached(); }
  std::shared_ptr<IDirectMessageClient> DirectChat() const override { return peers_.DirectChat(); }
  std::shared_ptr<IAccountCardExchange> AccountCards() const override { return peers_.AccountCards(); }
  std::shared_ptr<IChatHistoryPeerClient> History() const override { return transports_.History(); }
  std::shared_ptr<IChatBlobPeerClient> BlobClient() const override { return transports_.BlobClient(); }
  std::shared_ptr<IChatBlobPeerService> BlobService() const override { return transports_.BlobService(); }
  std::shared_ptr<delivery::IRelayLinks> RelayLinks() override {
    return node_ ? net_binding::AmpRelayLinks(*node_) : nullptr;
  }

  IPeerReach& Reach() override { return peers_; }
  const IPeerReach& Reach() const override { return peers_; }
  delivery::Audience CardAudience() const override {
    return gate_ ? net_binding::AudienceOf(gate_->Snapshot()->audience) : delivery::Audience::Contacts;
  }
  void RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    peers_.RegisterEndpoint(peer_key, multiaddr);
  }
  void RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) override {
    peers_.RegisterEndpoints(peer_key, multiaddrs);
  }
  void SecondPassed() override { peers_.TickWarmth(); } // the warm marks whose spell ran out come off
  void ReachDevice(const std::string& peer_id, std::function<void(bool reached)> done) override {
    WorkerPost post;
    {
      std::lock_guard lock(worker_mu_);
      post = worker_post_;
    }
    if (!post) {
      post = [](std::function<void()> task) { AppRuntime::PostWorkerNormal(std::move(task)); };
    }
    // The answer comes on the mesh's lane: the caller's continuation goes to a worker, never runs there.
    auto answer = [post = std::move(post), on_done = std::move(done)](const mesh::CircuitReachRoe& reached) {
      post([on_done, ok = static_cast<bool>(reached)]() { on_done(ok); });
    };
    // Judged by the device: the account it says it is of is not proved here.
    if (peers_.ReachOf(peer_id, peer_id) == PeerReach::Full) {
      connectivity_.TryEnsurePeerReachableAsync(peer_id, std::move(answer));
    } else {
      ReachOverARelay(peer_id, std::move(answer));
    }
  }

private:
  /** Outside the audience: a circuit through a relay, which shows neither end the other's address; never a punch. */
  void ReachOverARelay(const std::string& peer_id, mesh::CircuitReachDone done) {
    const auto unavailable = [](const mesh::CircuitReachDone& on_done) {
      on_done(mesh::CircuitReachFailure::Of(mesh::CircuitReachErr::Unavailable, "no circuit reach"));
    };
    std::shared_ptr<pp::SerialExecutor> lane = connectivity_.Lane();
    if (!lane) {
      unavailable(done);
      return;
    }
    // The circuit reach is read on the lane, where a rewire replaces it; a task posted before one touches nothing.
    lane->Post([connectivity = &connectivity_, token = connectivity_.ObjectsToken(),
                snapshot = connectivity_.ObjectsSnapshot(), peer_id, unavailable, done = std::move(done)]() mutable {
      mesh::ICircuitHopReach* circuit = pp::Lifetime::Alive(token, snapshot) ? connectivity->CircuitReach() : nullptr;
      if (!circuit) {
        unavailable(done);
        return;
      }
      circuit->TryEnsureCircuitOnlyAsync(peer_id, std::move(done), {});
    });
  }

  mesh::MeshConnectivity& connectivity_;
  const mesh::AddressDisclosureGate* gate_;
  /** The node the transports' ports are on, from an attach that succeeded to Detach. */
  std::unique_ptr<peer_rpc::PeerPorts> node_;
  /** Delivery's peer reach; before transports_, which rides its node and targets, so it outlives them. */
  PeerAccess peers_;
  /** Messaging's transports (chat history, chat blobs) on peers_'s node. */
  PeerTransports transports_;
  /** Where ReachDevice's answer runs: the last attach's (any thread reads it). */
  mutable std::mutex worker_mu_;
  WorkerPost worker_post_;
};

} // namespace

std::unique_ptr<RecordsNetwork> MeshRecordsNetwork(mesh::MeshConnectivity& connectivity,
                                                   const mesh::AddressDisclosureGate* gate,
                                                   RecordsNetwork::Stores stores) {
  return std::make_unique<MeshNetwork>(connectivity, gate, stores);
}

void RegisterDirectoryNodes(RecordsNetwork& network, const std::vector<mesh::MeshDirectoryNode>& nodes) {
  net_binding::ForEachRankedNode(nodes, [&network](const std::string& peer_id, const std::vector<std::string>& ranked) {
    network.RegisterEndpoints(peer_id, ranked);
  });
}

} // namespace pp::net_binding
