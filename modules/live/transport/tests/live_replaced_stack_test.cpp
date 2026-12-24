#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "common/metrics/MetricsRegistry.h"
#include "crypto/MlDsa.h"
#include "crypto/PeerId.h"
#include "live/transport/LivePaths.h"
#include "live/transport/LivePathsTransport.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/testing/host_testing.h"
#include "mesh/testing/mesh_harness_support.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {
namespace {

/** One device: a mesh host the test drives, its connectivity, and what live builds on them. */
struct Device {
  std::shared_ptr<pp::adp::VirtualClock> clock;
  std::shared_ptr<pp::adp::MemoryDatagramHub> net;
  mesh::MeshHost host{mesh::MeshExecutors{}, MetricsRegistry::Global()};
  mesh::MeshConnectivity connectivity;
  std::string peer_id;
  std::string address;

  Device(std::shared_ptr<pp::adp::VirtualClock> on_clock, std::shared_ptr<pp::adp::MemoryDatagramHub> on_net)
      : clock(std::move(on_clock)), net(std::move(on_net)) {
    mesh::MeshConnectivityDeps deps;
    deps.mesh = [this]() { return &host; };
    connectivity.SetDeps(std::move(deps));
  }
  ~Device() {
    connectivity.InvalidateAsyncOps();
    host.Stop();
    connectivity.ResetAfterMeshStop();
    connectivity.Clear();
  }

  /** Put a new stack under the host, which may be running on another, and wire on it: a fresh identity at `at`. */
  void Attach(const pp::adp::IpEndpoint& at) {
    auto keys = pp::crypto::MlDsa::GenerateKeyPair();
    ASSERT_TRUE(static_cast<bool>(keys));
    auto id = pp::crypto::PeerIdFromMlDsaPublicKey(keys->public_key);
    ASSERT_TRUE(static_cast<bool>(id));
    peer_id = *id;
    pp::amp::AmpStack::Config config;
    config.identity.ml_dsa_secret_key = std::move(keys->secret_key);
    config.identity.ml_dsa_public_key = std::move(keys->public_key);
    config.local_peer_id = peer_id;
    config.link_config = mesh::test::AmpMeshTestLinkConfig();
    auto stack =
        pp::amp::AmpStack::Create(std::make_shared<pp::adp::MemoryDatagramIo>(net, at), clock, std::move(config));
    ASSERT_TRUE(static_cast<bool>(stack));
    (*stack)->Runtime().SetAcceptInbound(true);
    auto listen = pp::amp::FormatAdpMultiaddr(at, peer_id);
    ASSERT_TRUE(static_cast<bool>(listen));
    address = *listen;
    connectivity.InvalidateAsyncOps(); // as before a stop: the stack under the host goes in the attach
    ASSERT_TRUE(mesh::test::AttachAmpStack(host, std::move(*stack), address).isOk());
    connectivity.ResetAfterMeshStop();
    connectivity.Wire();
  }

  /** The paths as the product makes them: on the host's connectivity and its guest. */
  std::shared_ptr<LivePaths> Paths() {
    LivePaths::Options options;
    options.protocol = LivePathsTransport::Protocol();
    options.timer_clock = clock.get();
    return LivePaths::Create(connectivity, options);
  }
};

/**
 * A stack put in another's place under a running host is a stop for what held the first (MeshHost::AmpGuest): what
 * live built goes before it, in the order of a stop, and what live builds after it is on the new one. Run under the
 * sanitizers, a tick or a listener left on the first stack is reported.
 */
class LiveReplacedStackTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    a_ = std::make_unique<Device>(clock_, net_);
    b_ = std::make_unique<Device>(clock_, net_);
    ASSERT_NO_FATAL_FAILURE(a_->Attach(pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000)));
    ASSERT_NO_FATAL_FAILURE(b_->Attach(pp::adp::IpEndpoint::V4(10, 0, 0, 2, 1000)));
    b_transport_ = std::make_unique<LivePathsTransport>(b_->Paths(), *b_->host.AmpGuest(), *clock_);
    b_transport_->Start();
    b_transport_->SetInboundHandler(AnswerInline([this](LivePairConnectParams& params, LivePairCallbacks& cbs) {
      params.media_key = key_;
      params.frame_context = "frames|pair";
      params.media_epoch = 1;
      params.offerer = false;
      cbs.on_connected = [this] { ++b_connected_; };
    }));
  }
  void TearDown() override {
    b_transport_.reset();
    b_.reset();
    a_.reset();
  }

  void RunUntil(const std::function<bool()>& done, const int rounds = 2000) {
    for (int i = 0; i < rounds && !done(); ++i) {
      a_->host.Tick();
      b_->host.Tick();
      clock_->Advance(10);
    }
  }

  void Connect(LivePathsTransport& from, const std::string& session_id) {
    ASSERT_TRUE(a_->host.RegisterEndpoint(b_->peer_id, b_->address).isOk());
    LivePairConnectParams params;
    params.peer_key = b_->peer_id;
    params.session_id = session_id;
    params.media_epoch = 1;
    params.media_key = key_;
    params.frame_context = "frames|pair";
    params.offerer = true;
    const int before = b_connected_;
    std::optional<LiveTransportRoe> answer;
    from.ConnectAsync(params, {}, [&answer](LiveTransportRoe r) { answer = std::move(r); }, 5000);
    RunUntil([&] { return answer.has_value() && b_connected_ > before; });
    ASSERT_TRUE(answer.has_value()) << session_id;
    ASSERT_TRUE(static_cast<bool>(*answer)) << session_id << ": " << answer->error().message;
    ASSERT_EQ(b_connected_, before + 1) << session_id;
    ASSERT_EQ(from.Phase(), LivePairSessionPhase::MediaReady) << session_id;
  }

  const ByteVector key_ = ByteVector(32, 0x5a);
  std::shared_ptr<pp::adp::VirtualClock> clock_ = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> net_ = pp::adp::MemoryDatagramIo::MakeHub();
  std::unique_ptr<Device> a_;
  std::unique_ptr<Device> b_;
  std::unique_ptr<LivePathsTransport> b_transport_;
  int b_connected_ = 0;
};

TEST_F(LiveReplacedStackTest, WhatHeldTheFirstStackGoesBeforeItAndTheNextIsOnTheNew) {
  std::shared_ptr<LivePaths> first_paths = a_->Paths();
  ASSERT_NE(first_paths, nullptr);
  auto first = std::make_unique<LivePathsTransport>(first_paths, *a_->host.AmpGuest(), *clock_);
  first->Start();
  ASSERT_NO_FATAL_FAILURE(Connect(*first, "call:1"));

  first.reset(); // the stop: before the stack goes
  EXPECT_TRUE(first_paths->Stopped());
  ASSERT_NO_FATAL_FAILURE(a_->Attach(pp::adp::IpEndpoint::V4(10, 0, 0, 3, 1000))); // no MeshHost::Stop between

  // Someone still holding the stopped paths reaches nothing of the stack that went, now or when it lets go. A minute:
  // past the heartbeats, and past the silence after which b gives up the call it had.
  RunUntil([] { return false; }, 6000);
  EXPECT_TRUE(first_paths->Stopped());
  first_paths.reset();

  auto second = std::make_unique<LivePathsTransport>(a_->Paths(), *a_->host.AmpGuest(), *clock_);
  second->Start();
  ASSERT_NO_FATAL_FAILURE(Connect(*second, "call:2"));
  second.reset();
}

// The order of an app's mesh stop (LiveHost): the transport is stopped before the stack goes, and freed after it.
TEST_F(LiveReplacedStackTest, ATransportStoppedBeforeTheStackGoesIsFreedAfterIt) {
  auto first = std::make_unique<LivePathsTransport>(a_->Paths(), *a_->host.AmpGuest(), *clock_);
  first->Start();
  ASSERT_NO_FATAL_FAILURE(Connect(*first, "call:1"));

  first->ClearInboundHandler();
  first->Stop();
  ASSERT_NO_FATAL_FAILURE(a_->Attach(pp::adp::IpEndpoint::V4(10, 0, 0, 3, 1000)));
  first.reset();                        // the stack it was on is gone
  RunUntil([] { return false; }, 6000); // past the silence after which b gives up the call it had

  auto second = std::make_unique<LivePathsTransport>(a_->Paths(), *a_->host.AmpGuest(), *clock_);
  second->Start();
  ASSERT_NO_FATAL_FAILURE(Connect(*second, "call:2"));
}

} // namespace
} // namespace pp::live
