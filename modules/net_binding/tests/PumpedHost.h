#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/OsUdpDatagramIo.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "core/crypto/MlDsa.h"
#include "core/runtime/AppRuntimeMeshExecutors.h"
#include "crypto/PeerId.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/testing/host_testing.h"
#include "mesh/testing/mesh_harness_support.h"
#include "net_binding/types/Names.h"
#include "peer_rpc/PeerPort.h"

#include <memory>
#include <string>
#include <utility>

namespace pp::net_binding {

/** A node of its own threads, on the ports a product has. */
struct PumpedHost {
  std::unique_ptr<mesh::MeshHost> host;
  /** Its connectivity, wired: the app's ports (MeshPort) are made on it. */
  std::unique_ptr<mesh::MeshConnectivity> connectivity;
  std::unique_ptr<PeerPorts> ports;
  std::string peer_id;
  std::string listen_ma;

  /** The app's shutdown order. */
  void Stop() {
    connectivity->InvalidateAsyncOps();
    host->Stop();
    connectivity->ResetAfterMeshStop();
    connectivity->Clear();
  }
};

/**
 * Wall-clock UDP host on 127.0.0.1 driven by its own MeshPump (a call probe's threading), its connectivity wired as the
 * app's: the transports open on the mesh's ports (MeshPort), reaching the peer first. `keys`: its node's, which its
 * PeerId is of (a product gives its device's).
 */
inline Roe<PumpedHost> MakePumpedHost(Roe<MlDsaKeyPair> keys = MlDsa::GenerateKeyPair()) {
  if (!keys) {
    return keys.error();
  }
  auto peer_id = pp::crypto::PeerIdFromMlDsaPublicKey(keys->public_key);
  if (!peer_id) {
    return peer_id.error();
  }
  auto bound = pp::adp::OsUdpDatagramIo::Bind(pp::adp::IpEndpoint::V4(127, 0, 0, 1, 0));
  if (!bound) {
    return Error(bound.error().message);
  }
  pp::amp::AmpStack::Config cfg;
  cfg.identity.ml_dsa_secret_key = std::move(keys->secret_key);
  cfg.identity.ml_dsa_public_key = std::move(keys->public_key);
  cfg.local_peer_id = *peer_id;
  cfg.link_config = mesh::test::AmpMeshTestLinkConfig();
  std::shared_ptr<pp::adp::DatagramIo> io = std::move(*bound);
  auto stack = pp::amp::AmpStack::Create(std::move(io), std::make_shared<pp::adp::WallClock>(), std::move(cfg));
  if (!stack) {
    return Error(stack.error().message);
  }
  (*stack)->Start();
  (*stack)->Runtime().SetAcceptInbound(true);
  auto ma = pp::amp::FormatAdpMultiaddr((*stack)->LocalEndpoint(), *peer_id);
  if (!ma) {
    return Error(ma.error().message);
  }
  PumpedHost out;
  out.host = std::make_unique<mesh::MeshHost>(AppRuntimeMeshExecutors(), MetricsRegistry::Global());
  out.peer_id = *peer_id;
  out.listen_ma = *ma;
  if (auto attached = mesh::test::AttachAmpStack(*out.host, std::move(*stack), *ma, mesh::test::AttachDrive::MeshPump);
      !attached) {
    return attached.error();
  }
  out.connectivity = std::make_unique<mesh::MeshConnectivity>();
  mesh::MeshConnectivityDeps deps;
  deps.mesh = [host = out.host.get()]() { return host; };
  out.connectivity->SetDeps(std::move(deps));
  out.connectivity->Wire();
  out.ports = MeshPeerPorts(*out.connectivity);
  return out;
}

} // namespace pp::net_binding
