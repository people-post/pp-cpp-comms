#include "net_binding/AmpDirectChatTransport.h"
#include "DirectSendWait.h"
#include "PumpedHost.h"

#include "peer_rpc/PeerPort.h"
#include "peer_rpc/PeerRpc.h"
#include "delivery/testing/TypedBlobFakes.h"

#include "common/runtime/AppRuntime.h"
#include "net_binding/types/Names.h"
#include "common/runtime/AppRuntime.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pp::net_binding {
namespace {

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

// A node stopped, or its wiring replaced, at any moment of a request: the mesh's port answers what it has not opened, an
// open channel tells its end, and the request is answered once.
TEST(AmpDirectChatMeshPumpTest, ARequestIsAnsweredOnceWhenItsNodeStopsOrIsRewired) {
  ASSERT_GE(sodium_init(), 0);
  AppRuntime::Initialize(AppRuntimeConfig{});
  for (const bool rewired : {false, true}) {
    for (int after_us = 0; after_us <= 30000; after_us = after_us == 0 ? 100 : after_us * 3 / 2) {
      SCOPED_TRACE((rewired ? "rewired after us=" : "stopped after us=") + std::to_string(after_us));
      auto a = MakePumpedHost();
      ASSERT_TRUE(static_cast<bool>(a)) << a.error().message;
      auto b = MakePumpedHost(); // it serves nothing, or holds the request unanswered
      ASSERT_TRUE(static_cast<bool>(b)) << b.error().message;
      auto held = std::make_shared<std::vector<std::shared_ptr<peer_rpc::PeerRpcReply>>>();
      auto held_mu = std::make_shared<std::mutex>();
      peer_rpc::PeerRpcServer server(peer_rpc::PeerRpcServer::Options{
          .inbound_policy = amp::InboundReplyPolicy(AmpDirectChatTransport::OpenPolicy()),
          .handler = [held, held_mu](std::vector<std::vector<uint8_t>>, const std::string&,
                                     std::shared_ptr<peer_rpc::PeerRpcReply> reply) {
            std::lock_guard lock(*held_mu);
            held->push_back(std::move(reply));
          }});
      ASSERT_TRUE(server.Attach(b->ports->Port(kDirectChatProtocolId, AmpDirectChatTransport::OpenPolicy())));
      ASSERT_TRUE(static_cast<bool>(a->host->RegisterEndpoint(b->peer_id, b->listen_ma)));
      auto told = std::make_shared<std::atomic<int>>(0);
      const auto port = a->ports->Port(kDirectChatProtocolId, AmpDirectChatTransport::OpenPolicy());
      peer_rpc::AskPeer(port,
                        peer_rpc::PeerRpcRequest{.peer_id = b->peer_id,
                                                 .reach = PeerReach::Full,
                                                 .frames = {{1, 2, 3}},
                                                 .timeout = std::chrono::minutes(2)},
                        [told](peer_rpc::PeerRpcRoe) { told->fetch_add(1); });
      std::this_thread::sleep_for(std::chrono::microseconds(after_us));
      if (rewired) {
        a->connectivity->ResetDialRegistry();
        a->connectivity->Wire();
      }
      a->Stop(); // a rewire leaves an open channel as it is: its node's end ends it
      EXPECT_EQ(told->load(), 1);
      server.Stop();
      {
        std::lock_guard lock(*held_mu);
        held->clear();
      }
      b->Stop();
    }
  }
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
