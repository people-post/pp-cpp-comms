#include "live/hub/LiveHost.h"

#include "live/transport/LivePathsTransport.h"
#include "live/transport/MonotonicClock.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/live/LivePaths.h"

#include <optional>
#include <utility>

namespace pp::live {

LiveHost::LiveHost(Deps deps) : deps_(deps) {
  redirectLogger("LiveHost");
}

LiveHost::~LiveHost() {
  // The doorway answers through the registrations held here, and rides the transport: both go before them.
  ReleaseDevice();
  if (transport_) {
    transport_->ClearInboundHandler();
    transport_->Stop();
  }
}

// --- This device's live side ----------------------------------------------------------------------------------------

void LiveHost::UseDevice(LiveDevice* lent) {
  ReleaseDevice();
  if (lent) {
    device_ = lent;
  } else {
    own_device_ = std::make_unique<LiveDevice>();
    device_ = own_device_.get();
  }
}

void LiveHost::ReleaseDevice() {
  if (device_ && device_ != own_device_.get()) {
    device_->Reset(); // the device's live side as new for the next one (its seat, doorway and relay were ours)
  } else if (device_) {
    device_->DropDoorway();
  }
  device_ = nullptr;
  own_device_.reset();
}

// --- The pair transport --------------------------------------------------------------------------------------------

bool LiveHost::StartTransport(mesh::MeshHost& mesh, mesh::MeshConnectivity& connectivity) {
  transport_.reset();
  if (!mesh.IsRunning()) {
    return false;
  }
  // The pair's paths are the mesh's: its live paths on the connectivity's port, timed on a monotonic clock (the Amp
  // clock follows the wall clock); the legs post and time on Amp's lane.
  std::optional<pp::amp::AmpGuest> lane = mesh.AmpGuest();
  mesh::LivePaths::Options options;
  options.timer_clock = &MonotonicClock::Process();
  options.protocol = LivePathsTransport::Protocol(); // the realtime protocol: the mesh names no product protocol (v12)
  std::shared_ptr<mesh::LivePaths> paths = lane ? mesh::LivePaths::Create(connectivity, options) : nullptr;
  if (!paths) {
    log().warning << "pair transport unavailable (the mesh's live paths need Amp and a wired connectivity)";
    return false;
  }
  transport_ = std::make_unique<LivePathsTransport>(std::move(paths), *lane, MonotonicClock::Process());
  transport_->Start();
  log().info << "pair transport=live-paths";
  return true;
}

ILiveTransport* LiveHost::Transport() {
  if (test_transport_) {
    return test_transport_;
  }
  return transport_.get();
}

void LiveHost::StopTransport() {
  if (ILiveTransport* transport = Transport()) {
    transport->ClearInboundHandler();
    transport->Stop();
  }
}

void LiveHost::DetachTransport() {
  if (ILiveTransport* transport = Transport()) {
    transport->DetachAll();
  }
}

void LiveHost::ReleaseTransport() {
  transport_.reset();
}

// --- The doorway's routing -----------------------------------------------------------------------------------------

Roe<void> LiveHost::Register(const std::string& ns, LiveInboundPorts ports) {
  if (ns.empty()) {
    return Error("a namespace names the sessions it answers for");
  }
  for (const auto& [taken, unused] : namespaces_) {
    (void)unused;
    if (taken.starts_with(ns) || ns.starts_with(taken)) {
      return Error("the namespace " + ns + " meets " + taken + ", registered already");
    }
  }
  namespaces_.emplace(ns, std::move(ports));
  log().info << "doorway answers for " << ns;
  return {};
}

void LiveHost::Unregister(const std::string& ns) {
  namespaces_.erase(ns);
}

const LiveInboundPorts* LiveHost::PortsFor(const std::string& session_id) const {
  for (const auto& [ns, ports] : namespaces_) {
    if (session_id.starts_with(ns)) {
      return &ports;
    }
  }
  return nullptr;
}

LiveInboundPorts LiveHost::RoutedPorts() {
  // Each question goes to the product whose namespace names the session; none: the session is not open here.
  LiveInboundPorts routed;
  routed.session_open = [this](const std::string& session_id) {
    const LiveInboundPorts* ports = PortsFor(session_id);
    return ports && ports->session_open && ports->session_open(session_id);
  };
  routed.takes_pair = [this](const std::string& session_id) {
    const LiveInboundPorts* ports = PortsFor(session_id);
    return !ports || !ports->takes_pair || ports->takes_pair(session_id);
  };
  routed.load_key = [this](const std::string& session_id, const uint32_t epoch) -> std::optional<ByteVector> {
    const LiveInboundPorts* ports = PortsFor(session_id);
    return ports && ports->load_key ? ports->load_key(session_id, epoch) : std::nullopt;
  };
  routed.frame_context = [this](const std::string& session_id) {
    const LiveInboundPorts* ports = PortsFor(session_id);
    return ports && ports->frame_context ? ports->frame_context(session_id) : std::string{};
  };
  routed.relay_only = [this](const std::string& session_id) {
    const LiveInboundPorts* ports = PortsFor(session_id);
    return ports && ports->relay_only && ports->relay_only(session_id);
  };
  routed.on_accepted = [this](const LiveInboundHello& hello) {
    const LiveInboundPorts* ports = PortsFor(hello.session_id);
    return ports && ports->on_accepted ? ports->on_accepted(hello) : LivePairCallbacks{};
  };
  return routed;
}

LiveDoorway& LiveHost::BuildDoorway(ILiveTransport& transport, OwnerOutbox<DoorwayEvent> outbox) {
  LiveDoorway& doorway = device_->BuildDoorway(transport);
  doorway.SetOutbox(std::move(outbox));
  doorway.SetPorts(RoutedPorts());
  return doorway;
}

} // namespace pp::live
