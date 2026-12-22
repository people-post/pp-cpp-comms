#include "net_binding/AmpRelayLinks.h"

#include "net_binding/AmpRelayTransport.h"
#include "net_binding/AmpRelayWatch.h"
#include "net_binding/AmpStoreChannel.h"

#include <utility>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

namespace {

class PortRelayLinks final : public IRelayLinks {
public:
  PortRelayLinks(std::shared_ptr<PeerPort> call, std::shared_ptr<PeerPort> watch, std::shared_ptr<PeerPort> store)
      : call_(std::move(call)), watch_(std::move(watch)), store_(std::move(store)) {}

  std::shared_ptr<IRelayLink> Link(const std::string& relay_peer_id, std::vector<std::string> hints) override {
    return std::make_shared<AmpRelayTransport>(call_, relay_peer_id, std::move(hints));
  }
  std::shared_ptr<IStoreChannelOpener> StoreOpener(const std::string& relay_peer_id,
                                                   std::vector<std::string> hints) override {
    if (store_ == nullptr) {
      return nullptr;
    }
    return std::make_shared<AmpStoreChannelOpener>(store_, relay_peer_id, std::move(hints));
  }
  std::shared_ptr<IRelayWatch> Watch(RelayWatchOptions options) override {
    return std::make_shared<AmpRelayWatch>(watch_, std::move(options));
  }
  void NameRelays(const std::string& peer_id, const std::vector<std::string>& relays) override {
    call_->NameRelays(peer_id, relays);
  }

private:
  std::shared_ptr<PeerPort> call_;
  std::shared_ptr<PeerPort> watch_;
  std::shared_ptr<PeerPort> store_;
};

} // namespace

std::shared_ptr<IRelayLinks> AmpRelayLinks(PeerPorts& ports) {
  std::shared_ptr<PeerPort> call = ports.Port(kRpcRelayProtocolId, RelayCallPolicy());
  std::shared_ptr<PeerPort> watch = ports.Port(kRpcRelayProtocolId, RelayWatchPolicy());
  std::shared_ptr<PeerPort> store = ports.Port(std::string(kRelayStoreProtocol), RelayStoreChannelPolicy());
  if (call == nullptr) {
    return nullptr;
  }
  return std::make_shared<PortRelayLinks>(std::move(call), std::move(watch), std::move(store));
}

} // namespace pp::net_binding
