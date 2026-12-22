#pragma once

#include "peer_rpc/PeerPort.h"

#include <memory>
#include <optional>
#include <string>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * A node whose ports reach no one: each serves, opens nothing and has no guest view. Enough for transports to be built,
 * started and stopped on it (PeerTransports::Attach) without a mesh.
 */
class QuietPeerPorts final : public peer_rpc::PeerPorts {
public:
  std::shared_ptr<peer_rpc::PeerPort> Port(const std::string& protocol_id, pp::amp::ChannelPolicy) override {
    return std::make_shared<QuietPort>(protocol_id);
  }
  std::optional<pp::amp::AmpGuest> Guest() const override { return std::nullopt; }
  void Prefetch(const std::string&) override {}

private:
  class QuietPort final : public peer_rpc::PeerPort {
  public:
    explicit QuietPort(std::string protocol_id) : protocol_id_(std::move(protocol_id)) {}
    const std::string& ProtocolId() const override { return protocol_id_; }
    bool Serve(pp::amp::ProtocolPort::Inbound) override { return true; }
    void StopServing() override {}
    void Open(const std::string&, peer_rpc::PeerReach, std::chrono::milliseconds, pp::amp::PortHandlers,
              mesh::MeshPortOpenCb) override {}
    void Warm(const std::string&) override {}
    void ClearWarm(const std::string&) override {}
    std::optional<pp::amp::AmpGuest> Guest() const override { return std::nullopt; }

  private:
    std::string protocol_id_;
  };
};

} // namespace pp::net_binding
