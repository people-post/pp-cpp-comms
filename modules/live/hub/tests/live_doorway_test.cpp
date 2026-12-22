// The device's doorway for inbound pair hellos (V056; LiveDevice holds it): a hello is answered at once, accepted with
// its key or refused without one, and the handler dropped at teardown. From calls' call_media_connect_coordinator_test.
#include "live/hub/LiveDoorway.h"
#include "live/testing/LoopbackOutbox.h"
#include "live/testing/OnOwner.h"
#include "live/testing/PairPathFakes.h"

#include "live/types/MediaSessionsOwner.h"
#include "common/runtime/AppRuntime.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include "live/types/Names.h"

namespace pp::live {
namespace {

constexpr const char* kPeer = "12D3KooWConnectPeer";

class LiveDoorwayTest : public ::testing::Test {
protected:
  void SetUp() override {
    AppRuntime::Initialize(MediaSessionsManualRuntimeConfig());
    AppRuntime::InitializeUI();
    transport_ = std::make_unique<live_testing::FakePairTransport>();
    doorway_ = std::make_unique<LiveDoorway>(*transport_);
    doorway_events_ = DoorwayLoopback(doorway_.get());
  }

  void TearDown() override {
    OnMediaSessionsOwner([&] { doorway_->Shutdown(); });
    AppRuntime::Shutdown();
    doorway_events_.reset();
    doorway_.reset();
    transport_.reset();
    AppRuntime::ShutdownUI();
  }

  /** The fixture plays the product for the doorway. */
  static std::unique_ptr<LoopbackOutbox<DoorwayEvent>> DoorwayLoopback(LiveDoorway* doorway) {
    auto loop =
        std::make_unique<LoopbackOutbox<DoorwayEvent>>([doorway](DoorwayEvent& event) { doorway->Handle(event); });
    doorway->SetOutbox(loop->Get());
    return loop;
  }

  std::unique_ptr<live_testing::FakePairTransport> transport_;
  std::unique_ptr<LiveDoorway> doorway_;
  std::unique_ptr<LoopbackOutbox<DoorwayEvent>> doorway_events_;
};

/** Ports backed by test state (read on the calls owner). */
struct InboundFixture {
  std::atomic<bool> session_open{true};
  std::atomic<bool> takes_pair{true};
  std::atomic<bool> key_stored{false};
  std::atomic<bool> may_take{true};
  std::string asked_about; // the peer the last may_take named
  std::atomic<int> accepted{0};
  std::mutex mu;
  std::string accepted_peer;

  LiveInboundPorts Ports() {
    LiveInboundPorts ports;
    ports.session_open = [this](const std::string&) { return session_open.load(); };
    ports.takes_pair = [this](const std::string&) { return takes_pair.load(); };
    ports.may_take = [this](const std::string&, const std::string& peer_key) {
      std::lock_guard lock(mu);
      asked_about = peer_key;
      return may_take.load();
    };
    ports.load_key = [this](const std::string&, uint32_t) -> std::optional<ByteVector> {
      if (key_stored.load()) {
        return ByteVector(32, 0x22);
      }
      return std::nullopt;
    };
    ports.on_accepted = [this](const LiveInboundHello& hello) {
      {
        std::lock_guard lock(mu);
        accepted_peer = hello.peer_id;
      }
      accepted.fetch_add(1);
      LivePairCallbacks cbs;
      cbs.on_connected = []() {};
      return cbs;
    };
    return ports;
  }
};

LivePairConnectParams InboundParams() {
  LivePairConnectParams p;
  p.session_id = "call:inbound";
  p.media_epoch = 1;
  p.peer_key = kPeer;
  p.offerer = true;
  return p;
}

TEST_F(LiveDoorwayTest, InboundRejectedWithoutOpenSession) {
  InboundFixture fx;
  fx.session_open = false;
  fx.key_stored = true;
  doorway_->SetPorts(fx.Ports());
  auto params = InboundParams();
  LivePairCallbacks cbs;
  ASSERT_TRUE(transport_->DeliverHello(params, cbs));
  EXPECT_TRUE(params.media_key.empty()) << "empty key → transport NACKs";
  EXPECT_FALSE(cbs.on_connected);
  EXPECT_EQ(fx.accepted.load(), 0);
}

// LS009 change 7: once the session's relay has it, a pair hello is refused as one for a session no longer open (it
// was accepted and then ignored).
TEST_F(LiveDoorwayTest, AHelloForASessionTheRelayHasIsRefused) {
  InboundFixture fx;
  fx.takes_pair = false;
  fx.key_stored = true;
  doorway_->SetPorts(fx.Ports());
  auto params = InboundParams();
  LivePairCallbacks cbs;
  ASSERT_TRUE(transport_->DeliverHello(params, cbs));
  EXPECT_TRUE(params.media_key.empty()) << "refused: the transport NACKs";
  EXPECT_FALSE(cbs.on_connected);
  EXPECT_EQ(fx.accepted.load(), 0);
}

TEST_F(LiveDoorwayTest, InboundAcceptedWhenKeyStored) {
  InboundFixture fx;
  fx.key_stored = true;
  doorway_->SetPorts(fx.Ports());
  auto params = InboundParams();
  LivePairCallbacks cbs;
  ASSERT_TRUE(transport_->DeliverHello(params, cbs));
  EXPECT_EQ(params.media_key.size(), 32u);
  EXPECT_TRUE(cbs.on_connected);
  EXPECT_EQ(fx.accepted.load(), 1);
  std::lock_guard lock(fx.mu);
  EXPECT_EQ(fx.accepted_peer, kPeer) << "owner gets the dialer's mesh PeerId";
}

// LS009 change 2: the key rides the invite, so a hello whose key is not stored has none coming. It is refused at once
// (the offerer tries again), never parked.
TEST_F(LiveDoorwayTest, AHelloWithoutItsKeyIsRefusedAtOnce) {
  InboundFixture fx;
  doorway_->SetPorts(fx.Ports());
  auto params = InboundParams();
  LivePairCallbacks cbs;
  ASSERT_TRUE(transport_->DeliverHello(params, cbs)) << "answered in the same step";
  EXPECT_TRUE(params.media_key.empty()) << "empty key → transport NACKs";
  EXPECT_FALSE(cbs.on_connected);
  EXPECT_EQ(fx.accepted.load(), 0);
}

// A peer the product's key gate refuses (a guest taken out) is refused at the door, its key never loaded, whatever
// epoch it names.
TEST_F(LiveDoorwayTest, AHelloFromAPeerThatMayNotHoldTheKeyIsRefused) {
  InboundFixture fx;
  fx.key_stored = true;
  fx.may_take = false;
  doorway_->SetPorts(fx.Ports());
  auto params = InboundParams();
  LivePairCallbacks cbs;
  ASSERT_TRUE(transport_->DeliverHello(params, cbs));
  EXPECT_TRUE(params.media_key.empty()) << "refused: the transport NACKs";
  EXPECT_FALSE(cbs.on_connected);
  EXPECT_EQ(fx.accepted.load(), 0);
  std::lock_guard lock(fx.mu);
  EXPECT_EQ(fx.asked_about, kPeer) << "asked about the dialer, as the mesh authenticates it";
}

// Teardown drops the raw-this handler; a later hello reaches nothing.
TEST_F(LiveDoorwayTest, ShutdownDropsTheHandler) {
  InboundFixture fx;
  fx.key_stored = true;
  doorway_->SetPorts(fx.Ports());
  OnMediaSessionsOwner([&] { doorway_->Shutdown(); });
  auto again = InboundParams();
  LivePairCallbacks again_cbs;
  EXPECT_FALSE(transport_->DeliverHello(again, again_cbs)) << "handler cleared";
  EXPECT_EQ(fx.accepted.load(), 0);
}

// A replacement doorway installs its handler before the old one is destroyed: the old one must not
// clear it on its way out.
TEST_F(LiveDoorwayTest, DestroyingOldDoorwayKeepsReplacementHandler) {
  InboundFixture old_fx;
  InboundFixture new_fx;
  new_fx.key_stored = true;
  doorway_->SetPorts(old_fx.Ports());
  auto replacement = std::make_unique<LiveDoorway>(*transport_);
  auto replacement_events = DoorwayLoopback(replacement.get());
  replacement->SetPorts(new_fx.Ports());
  doorway_events_.reset();
  OnMediaSessionsOwner([&] { doorway_ = std::move(replacement); }); // destroys the old doorway
  doorway_events_ = std::move(replacement_events);
  auto params = InboundParams();
  LivePairCallbacks cbs;
  ASSERT_TRUE(transport_->DeliverHello(params, cbs));
  EXPECT_EQ(new_fx.accepted.load(), 1);
  EXPECT_EQ(old_fx.accepted.load(), 0);
}

} // namespace
} // namespace pp::live
