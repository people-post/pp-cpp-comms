#include "net_binding/MeshRecordsNetwork.h"

#include "net_binding/AmpRelayLinks.h"
#include "net_binding/MeshAudience.h"
#include "net_binding/PeerPort.h"
#include "net_binding/PeerAccess.h"
#include "net_binding/PeerTransports.h"

#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {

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
    peers_.SetPorts(std::move(reach));
  }
  void SetProfileDataDir(std::string profile_data_dir) override {
    transports_.SetProfileDataDir(std::move(profile_data_dir));
  }
  void SetContent(std::shared_ptr<CasStore> content) override { transports_.SetContent(std::move(content)); }

  bool Attach(WorkerPost worker_post) override {
    std::unique_ptr<delivery::PeerPorts> node = delivery::MeshPeerPorts(connectivity_);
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
  IDirectMessageClient* DirectChat() const override { return peers_.DirectChat(); }
  IAccountCardExchange* AccountCards() const override { return peers_.AccountCards(); }
  std::shared_ptr<IChatHistoryPeerClient> History() const override { return transports_.History(); }
  std::shared_ptr<IChatBlobPeerClient> BlobClient() const override { return transports_.BlobClient(); }
  std::shared_ptr<IChatBlobPeerService> BlobService() const override { return transports_.BlobService(); }
  std::shared_ptr<delivery::IRelayLinks> RelayLinks() override {
    return node_ ? delivery::AmpRelayLinks(*node_) : nullptr;
  }

  IPeerReach& Reach() override { return peers_; }
  const IPeerReach& Reach() const override { return peers_; }
  delivery::Audience CardAudience() const override {
    return gate_ ? delivery::AudienceOf(gate_->Snapshot()->audience) : delivery::Audience::Contacts;
  }
  void RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    peers_.RegisterEndpoint(peer_key, multiaddr);
  }
  void RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) override {
    peers_.RegisterEndpoints(peer_key, multiaddrs);
  }
  void TickWarmth() override { peers_.TickWarmth(); }
  mesh::MeshPeerLinkSnapshot LinkSnapshot(const std::string& key) const override { return peers_.LinkSnapshot(key); }
  void ReachDevice(const std::string& peer_id, std::function<void(bool reached)> done) override {
    connectivity_.TryEnsurePeerReachableAsync(
        peer_id, [on_done = std::move(done)](mesh::CircuitReachRoe reached) { on_done(static_cast<bool>(reached)); });
  }

private:
  mesh::MeshConnectivity& connectivity_;
  const mesh::AddressDisclosureGate* gate_;
  /** The node the transports' ports are on, from an attach that succeeded to Detach. */
  std::unique_ptr<delivery::PeerPorts> node_;
  /** Delivery's peer reach; before transports_, which rides its node and targets, so it outlives them. */
  PeerAccess peers_;
  /** Messaging's transports (chat history, chat blobs) on peers_'s node. */
  PeerTransports transports_;
};

} // namespace

std::unique_ptr<RecordsNetwork> MeshRecordsNetwork(mesh::MeshConnectivity& connectivity,
                                                   const mesh::AddressDisclosureGate* gate,
                                                   RecordsNetwork::Stores stores) {
  return std::make_unique<MeshNetwork>(connectivity, gate, stores);
}

} // namespace pp::messaging
