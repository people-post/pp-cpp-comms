#include "peer_rpc/PeerPort.h"

#include "amp/link/AmpRuntime.h"
#include "common/Lifetime.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/reach/MeshReachPorts.h"

#include <utility>
#include "peer_rpc/types/Names.h"

namespace pp::peer_rpc {

namespace {

/** The mesh's port: MeshPort, its reach full or existing-link-only. */
class MeshPeerPort final : public PeerPort {
public:
  /** `connectivity` outlives the port (the hub's, like MeshPorts'). */
  MeshPeerPort(std::shared_ptr<mesh::MeshPort> port, mesh::MeshConnectivity& connectivity)
      : port_(std::move(port)), connectivity_(connectivity) {}

  const std::string& ProtocolId() const override { return port_->ProtocolId(); }
  bool Serve(pp::amp::ProtocolPort::Inbound on_inbound) override { return port_->Serve(std::move(on_inbound)); }
  void StopServing() override { port_->StopServing(); }

  void Open(const std::string& peer_id, const PeerReach reach, const std::chrono::milliseconds within,
            pp::amp::PortHandlers handlers, mesh::MeshPortOpenCb done) override {
    if (reach == PeerReach::Full) {
      port_->Open(peer_id, within, std::move(handlers), std::move(done));
      return;
    }
    mesh::PeerReachRequest request;
    if (reach == PeerReach::Service) {
      request.role = mesh::PeerReachRole::ThirdParty;
    } else {
      request.mode = mesh::PeerReachMode::ExistingLinkOnly;
    }
    port_->Open(peer_id, request, port_->Policy().cls, within, std::move(handlers), std::move(done));
  }

  void Warm(const std::string& peer_id) override { port_->Warm(peer_id); }
  void ClearWarm(const std::string& peer_id) override { port_->ClearWarm(peer_id); }
  std::optional<pp::amp::AmpGuest> Guest() const override { return port_->Guest(); }
  void NameRelays(const std::string& peer_id, const std::vector<std::string>& relays) override {
    connectivity_.RegisterPeerRelays(peer_id, relays);
  }

private:
  std::shared_ptr<mesh::MeshPort> port_;
  mesh::MeshConnectivity& connectivity_;
};

class MeshPorts final : public PeerPorts {
public:
  explicit MeshPorts(mesh::MeshConnectivity& connectivity) : connectivity_(connectivity) {}

  std::shared_ptr<PeerPort> Port(const std::string& protocol_id, pp::amp::ChannelPolicy policy) override {
    std::shared_ptr<mesh::MeshPort> port = connectivity_.Port(protocol_id, std::move(policy));
    return port ? std::make_shared<MeshPeerPort>(std::move(port), connectivity_) : nullptr;
  }

  std::optional<pp::amp::AmpGuest> Guest() const override {
    mesh::MeshHost* host = connectivity_.Mesh();
    return host ? host->AmpGuest() : std::nullopt;
  }

  void Prefetch(const std::string& peer_id) override { PostDial(peer_id, false); }
  void TryNow(const std::string& peer_id) override { PostDial(peer_id, true); }

private:
  /** A dial of `peer_id` on the lane, never waiting for its turn; `past_backoff` clears a failed dial's wait first. */
  void PostDial(const std::string& peer_id, bool past_backoff) {
    std::shared_ptr<pp::SerialExecutor> lane = connectivity_.Lane();
    if (!lane || peer_id.empty()) {
      return;
    }
    // The dial registry is read on the lane, where a rewire replaces it; a task posted before one touches nothing.
    lane->Post([connectivity = &connectivity_, token = connectivity_.ObjectsToken(),
                snapshot = connectivity_.ObjectsSnapshot(), peer_id, past_backoff]() {
      if (!pp::Lifetime::Alive(token, snapshot)) {
        return;
      }
      mesh::IDialRegistry* dial = connectivity->Dial();
      if (dial && dial->IsDialableByOwnAddress(peer_id) && !dial->IsConnected(peer_id)) {
        if (past_backoff) {
          dial->ClearDialBackoff(peer_id);
        }
        dial->EnsureAssociation(peer_id, {});
      }
    });
  }

  mesh::MeshConnectivity& connectivity_;
};

mesh::PeerLinkKind KindOf(const pp::amp::AmpRuntime& runtime, const pp::amp::LinkHandle link) {
  const std::optional<pp::amp::LinkSnapshotEx> snapshot = runtime.SnapshotOf(link);
  if (!snapshot) {
    return mesh::PeerLinkKind::Unknown;
  }
  switch (snapshot->path_kind) {
    case pp::amp::LinkPathKind::Direct:
      return mesh::PeerLinkKind::Direct;
    case pp::amp::LinkPathKind::Punched:
      return mesh::PeerLinkKind::Punched;
    case pp::amp::LinkPathKind::Carrier:
      return mesh::PeerLinkKind::Relayed;
  }
  return mesh::PeerLinkKind::Unknown;
}

/** Amp's port, with no reach: the peer's Connected link, or a dial of its registered addresses. */
class AmpPeerPort final : public PeerPort {
public:
  AmpPeerPort(pp::amp::AmpRuntime& runtime, std::shared_ptr<pp::amp::ProtocolPort> port)
      : runtime_(runtime), port_(std::move(port)) {}

  const std::string& ProtocolId() const override { return port_->ProtocolId(); }
  bool Serve(pp::amp::ProtocolPort::Inbound on_inbound) override { return port_->Serve(std::move(on_inbound)); }
  void StopServing() override { port_->StopServing(); }

  void Open(const std::string& peer_id, const PeerReach reach, const std::chrono::milliseconds within,
            pp::amp::PortHandlers handlers, mesh::MeshPortOpenCb done) override {
    pp::amp::AmpRuntime* runtime = &runtime_;
    if (reach == PeerReach::ExistingLinkOnly && !runtime->IsReachable(peer_id)) {
      runtime->PostToIo([done = std::move(done)]() {
        if (done) {
          done(pp::amp::PortOpenFailure::Of(pp::amp::PortOpenErr::NoAddress,
                                            "no link up to a peer outside the "
                                            "audience [ExistingLinkOnly]"));
        }
      });
      return;
    }
    port_->Open(peer_id, within, std::move(handlers), [runtime, done = std::move(done)](pp::amp::PortOpenRoe opened) {
      if (!done) {
        return;
      }
      if (!opened) {
        done(opened.error());
        return;
      }
      const mesh::PeerLinkKind kind = KindOf(*runtime, opened.value().link);
      done(mesh::MeshPortChannel{.channel = std::move(opened.value()), .kind = kind});
    });
  }

  void Warm(const std::string& peer_id) override { port_->Warm(peer_id); }
  void ClearWarm(const std::string& peer_id) override { port_->ClearWarm(peer_id); }
  std::optional<pp::amp::AmpGuest> Guest() const override { return runtime_.Guest(); }

private:
  pp::amp::AmpRuntime& runtime_;
  std::shared_ptr<pp::amp::ProtocolPort> port_;
};

class AmpPorts final : public PeerPorts {
public:
  explicit AmpPorts(pp::amp::AmpRuntime& runtime) : runtime_(runtime) {}

  std::shared_ptr<PeerPort> Port(const std::string& protocol_id, pp::amp::ChannelPolicy policy) override {
    std::shared_ptr<pp::amp::ProtocolPort> port = runtime_.Port(protocol_id, std::move(policy));
    return port ? std::make_shared<AmpPeerPort>(runtime_, std::move(port)) : nullptr;
  }

  std::optional<pp::amp::AmpGuest> Guest() const override { return runtime_.Guest(); }

  void Prefetch(const std::string& peer_id) override { PostDial(peer_id, false); }
  void TryNow(const std::string& peer_id) override { PostDial(peer_id, true); }

private:
  /** A dial of `peer_id` on Amp's io thread; `past_backoff` clears a failed dial's wait first. */
  void PostDial(const std::string& peer_id, bool past_backoff) {
    if (peer_id.empty()) {
      return;
    }
    runtime_.PostToIo([runtime = &runtime_, peer_id, past_backoff]() {
      if (!runtime->IsConnected(peer_id) && runtime->GetLinkSnapshot(peer_id).has_own_endpoint) {
        if (past_backoff) {
          runtime->ClearDialBackoff(peer_id);
        }
        runtime->EnsureAssociation(peer_id, [](pp::amp::LinkRoe) {});
      }
    });
  }

  pp::amp::AmpRuntime& runtime_;
};

} // namespace

std::unique_ptr<PeerPorts> MeshPeerPorts(mesh::MeshConnectivity& connectivity) {
  return std::make_unique<MeshPorts>(connectivity);
}

std::unique_ptr<PeerPorts> AmpPeerPorts(pp::amp::AmpRuntime& runtime) {
  return std::make_unique<AmpPorts>(runtime);
}

PeerTargets PeerTargets::Itself(const PeerReach reach) {
  PeerTargets targets;
  targets.reach_of = [reach](const std::string&, const std::string&) { return reach; };
  return targets;
}

std::vector<std::string> PeerTargets::PeerIdsOf(const std::string& key) const {
  if (key.empty()) {
    return {};
  }
  return peer_ids_of ? peer_ids_of(key) : std::vector<std::string>{key};
}

PeerReach PeerTargets::ReachOf(const std::string& key, const std::string& peer_id) const {
  return reach_of ? reach_of(key, peer_id) : PeerReach::ExistingLinkOnly;
}

bool PeerTargets::Linked(const pp::amp::AmpGuest& guest, const std::string& peer_id) {
  return guest.IsConnected(peer_id) || guest.IsReachable(peer_id);
}

std::string PeerTargets::Pick(const std::optional<pp::amp::AmpGuest>& guest, const std::string& key) const {
  if (!guest || key.empty()) {
    return {};
  }
  const std::vector<std::string> peer_ids = PeerIdsOf(key);
  for (const std::string& peer_id : peer_ids) {
    if (Linked(*guest, peer_id)) {
      return peer_id;
    }
  }
  for (const std::string& peer_id : peer_ids) {
    if (HasWay(guest, key, peer_id)) {
      return peer_id;
    }
  }
  return {};
}

bool PeerTargets::HasWay(const std::optional<pp::amp::AmpGuest>& guest, const std::string& key,
                         const std::string& peer_id) const {
  if (!guest || peer_id.empty()) {
    return false;
  }
  if (Linked(*guest, peer_id)) {
    return true;
  }
  return ReachOf(key, peer_id) != PeerReach::ExistingLinkOnly &&
         (guest->GetLinkSnapshot(peer_id).has_own_endpoint || (keeps_addresses && keeps_addresses(peer_id)));
}

std::string PeerTargets::PickToOpen(const std::optional<pp::amp::AmpGuest>& guest, const std::string& key) const {
  std::string peer_id = Pick(guest, key);
  BookAgain(peer_id);
  return peer_id;
}

void PeerTargets::BookAgain(const std::string& peer_id) const {
  if (book_again && !peer_id.empty()) {
    book_again(peer_id);
  }
}

std::function<void(std::chrono::milliseconds, std::function<void()>)> PostAfterOf(
    std::optional<pp::amp::AmpGuest> guest) {
  if (!guest) {
    return {};
  }
  return [guest = *guest](const std::chrono::milliseconds delay, std::function<void()> task) {
    (void)guest.PostAfter(delay, std::move(task));
  };
}

std::function<void(std::function<void()>)> PostToIoOf(std::optional<pp::amp::AmpGuest> guest) {
  if (!guest) {
    return {};
  }
  return [guest = *guest](std::function<void()> task) { guest.PostToIo(std::move(task)); };
}

} // namespace pp::peer_rpc
