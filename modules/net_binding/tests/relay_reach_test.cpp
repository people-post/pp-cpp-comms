#include "net_binding/AmpRelayTransport.h"
#include "net_binding/AmpRelayWatch.h"
#include "net_binding/AmpStoreChannel.h"
#include "peer_rpc/PeerPort.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

/** A port that opens nothing and keeps how each open would have reached its peer. */
class ReachKeepingPort final : public PeerPort {
public:
  const std::string& ProtocolId() const override { return protocol_id_; }
  bool Serve(pp::amp::ProtocolPort::Inbound) override { return false; }
  void StopServing() override {}
  void Open(const std::string& peer_id, PeerReach reach, std::chrono::milliseconds, pp::amp::PortHandlers,
            mesh::MeshPortOpenCb done) override {
    opens.emplace_back(peer_id, reach);
    done(pp::amp::PortOpenFailure::Of(pp::amp::PortOpenErr::NoAddress, "opens nothing"));
  }
  void Warm(const std::string&) override {}
  void ClearWarm(const std::string&) override {}
  std::optional<pp::amp::AmpGuest> Guest() const override { return std::nullopt; }

  std::vector<std::pair<std::string, PeerReach>> opens;

private:
  std::string protocol_id_ = "/test/1.0.0";
};

using Opens = std::vector<std::pair<std::string, PeerReach>>;

// A call, a held watch and the store's channel each open their relay as a service.
TEST(RelayReachTest, EachClientOfARelayOpensItAsAService) {
  const auto port = std::make_shared<ReachKeepingPort>();
  const Opens as_a_service{{"QmRelay", PeerReach::Service}};

  AmpRelayTransport transport(port, "QmRelay", {});
  EXPECT_FALSE(transport.Call("ping", Object()));
  EXPECT_EQ(std::exchange(port->opens, {}), as_a_service) << "a call";

  AmpRelayWatch::Options options;
  options.port = port;
  options.relay_peer_id = "QmRelay";
  options.signed_body = []() -> Roe<Object> { return Object(); };
  options.post_after = [](std::chrono::milliseconds, std::function<void()>) {}; // never again: one opening
  AmpRelayWatch watch(std::move(options));
  watch.Start();
  watch.Stop();
  EXPECT_EQ(std::exchange(port->opens, {}), as_a_service) << "a watch";

  AmpStoreChannelOpener store(port, "QmRelay", {});
  EXPECT_FALSE(store.Open());
  EXPECT_EQ(std::exchange(port->opens, {}), as_a_service) << "the store";
}

} // namespace
} // namespace pp::net_binding
