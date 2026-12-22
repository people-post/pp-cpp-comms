#include "messaging/hub/RecordsNetwork.h"

#include <utility>
#include "messaging/types/Names.h"

namespace pp::messaging {

namespace {

class NoPeerReach final : public IPeerReach {
public:
  bool Reaches(const std::string& key) const override {
    (void)key;
    return false;
  }
  bool Linked(const std::string& device) const override {
    (void)device;
    return false;
  }
  PeerLink LinkOf(const std::string& key) const override {
    (void)key;
    return {};
  }
  void NoteDirectChat(const std::string& peer_key, DirectChatEvent event) override {
    (void)peer_key;
    (void)event;
  }
  void NoteContact(const Contact& contact) override { (void)contact; }
};

class NoNetwork final : public RecordsNetwork {
public:
  void SetPorts(Ports ports) override { (void)ports; }
  void SetProfileDataDir(std::string profile_data_dir) override { (void)profile_data_dir; }
  void SetContent(std::shared_ptr<CasStore> content) override { (void)content; }
  bool Attach(WorkerPost worker_post) override {
    (void)worker_post;
    return false;
  }
  void Detach() override {}
  bool Attached() const override { return false; }
  std::shared_ptr<IDirectMessageClient> DirectChat() const override { return nullptr; }
  std::shared_ptr<IAccountCardExchange> AccountCards() const override { return nullptr; }
  std::shared_ptr<IChatHistoryPeerClient> History() const override { return nullptr; }
  std::shared_ptr<IChatBlobPeerClient> BlobClient() const override { return nullptr; }
  std::shared_ptr<IChatBlobPeerService> BlobService() const override { return nullptr; }
  std::shared_ptr<delivery::IRelayLinks> RelayLinks() override { return nullptr; }
  IPeerReach& Reach() override { return reach_; }
  const IPeerReach& Reach() const override { return reach_; }
  delivery::Audience CardAudience() const override { return delivery::Audience::Contacts; }
  void RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr) override {
    (void)peer_key;
    (void)multiaddr;
  }
  void RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs) override {
    (void)peer_key;
    (void)multiaddrs;
  }
  void SecondPassed() override {}
  mesh::MeshPeerLinkSnapshot LinkSnapshot(const std::string& key) const override {
    (void)key;
    return {};
  }
  void ReachDevice(const std::string& peer_id, std::function<void(bool reached)> done) override {
    (void)peer_id;
    if (done) {
      done(false);
    }
  }

private:
  NoPeerReach reach_;
};

} // namespace

std::unique_ptr<RecordsNetwork> NoRecordsNetwork() {
  return std::make_unique<NoNetwork>();
}

} // namespace pp::messaging
