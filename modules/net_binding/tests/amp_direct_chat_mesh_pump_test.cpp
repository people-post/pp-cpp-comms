#include "net_binding/AmpDirectChatTransport.h"
#include "DirectSendWait.h"
#include "core/runtime/AppRuntimeMeshExecutors.h"

#include "amp/L1/Clock.h"
#include "amp/L1/OsUdpDatagramIo.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "peer_rpc/PeerPort.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/testing/host_testing.h"
#include "mesh/testing/mesh_harness_support.h"
#include "delivery/testing/TypedBlobFakes.h"
#include "core/crypto/MlDsa.h"
#include "crypto/PeerId.h"

#include "common/runtime/AppRuntime.h"
#include "net_binding/types/Names.h"
#include "common/runtime/AppRuntime.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>

namespace pp::net_binding {
namespace {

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
 * app's: the transports open on the mesh's ports (MeshPort), reaching the peer first.
 */
Roe<PumpedHost> MakePumpedHost() {
  auto keys = MlDsa::GenerateKeyPair();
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

std::unique_ptr<AmpDirectChatTransport> MakeChat(PumpedHost& host) {
  auto port = host.ports->Port(kDirectChatProtocolId, AmpDirectChatTransport::OpenPolicy());
  if (!port) {
    return nullptr;
  }
  auto chat = std::make_unique<AmpDirectChatTransport>(
      std::move(port), [](std::function<void()> task) { AppRuntime::PostWorkerNormal(std::move(task)); });
  chat->SetTargets(PeerTargets::Itself(PeerReach::Full));
  return chat;
}

RelayEnvelope MakeEnvelope() {
  RelayEnvelope envelope;
  envelope.envelope_version = kRelayEnvelopeVersion;
  envelope.message_id = "m-pump";
  envelope.sender_contact_id = "account:a";
  envelope.sender_device = "QmTestDevice";
  envelope.route.kind = "direct";
  envelope.route.channel = ThreadChannel::E2e;
  envelope.body.e2e.payload_b64 = test::FakePayloadOfB64("hello over MeshPump"); // an AEAD blob (envelope v4)
  envelope.timestamp = 1;
  return envelope;
}

// A call probe runs AttachDrive::MeshPump and sends call control with the sync SendEnvelope from its UI thread (not the
// Drive thread). Hard lab: every invite timed out ("amp direct chat send timed out") after the probe moved off manual
// Tick (2026-09-25). On the mesh's port (v12): the send reaches the peer itself (its address booked under its PeerId)
// before it opens.
TEST(AmpDirectChatMeshPumpTest, SyncSendFromNonDriveThreadIsAcked) {
  ASSERT_GE(sodium_init(), 0);
  // Like the app: under MeshPump, L4 inbound handlers do their work on AppRuntime workers.
  AppRuntime::Initialize(AppRuntimeConfig{});
  auto a = MakePumpedHost();
  ASSERT_TRUE(static_cast<bool>(a)) << a.error().message;
  auto b = MakePumpedHost();
  ASSERT_TRUE(static_cast<bool>(b)) << b.error().message;

  auto a_chat = MakeChat(*a);
  auto b_chat = MakeChat(*b);
  ASSERT_NE(a_chat, nullptr);
  ASSERT_NE(b_chat, nullptr);
  std::atomic<bool> received{false};
  b_chat->SetInboundHandler(
      [&received](RelayEnvelope, std::string) { received.store(true, std::memory_order_release); });
  a_chat->Start();
  b_chat->Start();

  ASSERT_TRUE(static_cast<bool>(a->host->RegisterEndpoint(b->peer_id, b->listen_ma)));
  auto sent = test::SendAndWait(*a_chat, b->peer_id, MakeEnvelope(), {});
  EXPECT_TRUE(static_cast<bool>(sent)) << sent.error().message;

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (!received.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(received.load(std::memory_order_acquire));

  EXPECT_TRUE(a->host->AmpGuest()->IsConnected(b->peer_id)) << "the port's reach dialed it";

  a_chat.reset();
  b_chat.reset();
  a->Stop();
  b->Stop();
  AppRuntime::Shutdown();
}

// A transport's call may hold its port past the mesh's stop (it copied the port before its transport stopped). The port
// is detached by the stop (pp-cpp-mesh's MeshPort): Guest is none, Warm does nothing and an open answers a failure, and
// none of them reaches the host that went.
TEST(AmpDirectChatMeshPumpTest, APortHeldPastTheMeshStopAnswersWithoutTheMesh) {
  ASSERT_GE(sodium_init(), 0);
  AppRuntime::Initialize(AppRuntimeConfig{});
  auto a = MakePumpedHost();
  ASSERT_TRUE(static_cast<bool>(a)) << a.error().message;
  std::shared_ptr<PeerPort> port = a->ports->Port(kDirectChatProtocolId, AmpDirectChatTransport::OpenPolicy());
  ASSERT_NE(port, nullptr);
  ASSERT_TRUE(port->Guest().has_value());

  // The app's order: the mesh stops and its host goes; the connectivity (the mesh owner's) stays.
  a->Stop();
  a->ports.reset();
  a->host.reset();

  EXPECT_FALSE(port->Guest().has_value());
  port->Warm("QmGonePeer");
  port->ClearWarm("QmGonePeer");
  auto answered = std::make_shared<std::promise<bool>>();
  auto future = answered->get_future();
  port->Open("QmGonePeer", PeerReach::Full, std::chrono::seconds(1), {},
             [answered](mesh::MeshPortOpenRoe opened) { answered->set_value(static_cast<bool>(opened)); });
  ASSERT_EQ(future.wait_for(std::chrono::seconds(10)), std::future_status::ready) << "the open was never answered";
  EXPECT_FALSE(future.get());
  port->Open("QmGonePeer", PeerReach::ExistingLinkOnly, std::chrono::seconds(1), {}, [](mesh::MeshPortOpenRoe) {});

  port.reset(); // the last holder lets go, after the mesh
  AppRuntime::Shutdown();
}

} // namespace
} // namespace pp::net_binding
