#include "net_binding/AmpAccountCardTransport.h"

#include "peer_rpc/PeerPort.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <functional>
#include <string>
#include <thread>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

TEST(AmpAccountCardTransportTest, OneRequestOneAnswerNamingTheAskingDevice) {
  ASSERT_GE(sodium_init(), 0);
  auto created = mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint(harness->peer_id_b, harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint(harness->peer_id_a, harness->ma_a)));
  auto ports_a = AmpPeerPorts(*harness->runtime_a);
  auto ports_b = AmpPeerPorts(*harness->runtime_b);
  AmpAccountCardTransport a(ports_a->Port(kAccountCardProtocolId, AmpAccountCardTransport::OpenPolicy()), {});
  AmpAccountCardTransport b(ports_b->Port(kAccountCardProtocolId, AmpAccountCardTransport::OpenPolicy()), {});
  a.SetTargets(PeerTargets::Itself(PeerReach::Full));
  a.Start();
  b.Start();

  std::string asked_by;
  b.SetAnswer([&](const AccountCardRequest& request, const std::string& remote_peer_id) {
    asked_by = remote_peer_id;
    return AccountCardReply{.key_card = KeyCard{.account_id = request.account_id,
                                                .signing_public_key_b64 = "s",
                                                .kem_public_key_b64 = "k",
                                                .kem_binding_b64 = "b"}};
  });

  std::mutex mu;
  std::condition_variable cv;
  std::optional<Roe<AccountCardReply>> got;
  a.FetchAsync(harness->peer_id_b, AccountCardRequest{.account_id = "account:bob"}, [&](Roe<AccountCardReply> reply) {
    std::lock_guard lock(mu);
    got = std::move(reply);
    cv.notify_one();
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (std::chrono::steady_clock::now() < deadline) {
    harness->PumpBoth();
    std::unique_lock lock(mu);
    if (cv.wait_for(lock, std::chrono::milliseconds(10), [&] { return got.has_value(); })) {
      break;
    }
  }
  ASSERT_TRUE(got.has_value());
  ASSERT_TRUE(*got) << got->error().message;
  ASSERT_TRUE((*got)->key_card.has_value());
  EXPECT_EQ((*got)->key_card->account_id, "account:bob");
  EXPECT_EQ(asked_by, harness->peer_id_a) << "the server sees the link's authenticated PeerId";
  a.Stop();
  b.Stop();
}

// A reply arrives on the io lane; what the caller does with it (verify the card, write the card store and
// contacts.json) runs on the worker, never inside the lane's turn.
TEST(AmpAccountCardTransportTest, TheCallersContinuationRunsOnTheWorkerNotTheLane) {
  ASSERT_GE(sodium_init(), 0);
  auto created = mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint(harness->peer_id_b, harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint(harness->peer_id_a, harness->ma_a)));
  auto ports_a = AmpPeerPorts(*harness->runtime_a);
  auto ports_b = AmpPeerPorts(*harness->runtime_b);
  std::mutex queue_mu;
  std::vector<std::function<void()>> worker_queue; // the test is the worker: it runs these after pumping
  AmpAccountCardTransport a(ports_a->Port(kAccountCardProtocolId, AmpAccountCardTransport::OpenPolicy()),
                            [&](std::function<void()> task) {
                              std::lock_guard lock(queue_mu);
                              worker_queue.push_back(std::move(task));
                            });
  AmpAccountCardTransport b(ports_b->Port(kAccountCardProtocolId, AmpAccountCardTransport::OpenPolicy()), {});
  a.SetTargets(PeerTargets::Itself(PeerReach::Full));
  a.Start();
  b.Start();
  b.SetAnswer([](const AccountCardRequest& request, const std::string&) {
    return AccountCardReply{.key_card = KeyCard{.account_id = request.account_id,
                                                .signing_public_key_b64 = "s",
                                                .kem_public_key_b64 = "k",
                                                .kem_binding_b64 = "b"}};
  });

  bool on_worker = false;
  std::optional<bool> answered_on_worker;
  a.FetchAsync(harness->peer_id_b, AccountCardRequest{.account_id = "account:bob"},
               [&](Roe<AccountCardReply> reply) { answered_on_worker = on_worker && static_cast<bool>(reply); });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
  bool queued = false;
  while (!queued && std::chrono::steady_clock::now() < deadline) {
    harness->PumpBoth();
    std::lock_guard lock(queue_mu);
    queued = !worker_queue.empty();
  }
  ASSERT_TRUE(queued) << "the reply never came";
  EXPECT_FALSE(answered_on_worker.has_value()) << "the continuation ran inside the lane's turn";
  std::vector<std::function<void()>> tasks;
  {
    std::lock_guard lock(queue_mu);
    tasks.swap(worker_queue);
  }
  on_worker = true;
  for (auto& task : tasks) {
    task();
  }
  on_worker = false;
  ASSERT_TRUE(answered_on_worker.has_value());
  EXPECT_TRUE(*answered_on_worker);
  a.Stop();
  b.Stop();
}

/** A's transport asking B's over Amp's ports, B answering every ask; the test says what A's dial book holds of B. */
class CardAskTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_GE(sodium_init(), 0);
    auto created = mesh::test::AmpMeshHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created));
    mesh_ = std::move(*created);
    ports_a_ = AmpPeerPorts(*mesh_->runtime_a);
    ports_b_ = AmpPeerPorts(*mesh_->runtime_b);
    a_ = std::make_unique<AmpAccountCardTransport>(
        ports_a_->Port(kAccountCardProtocolId, AmpAccountCardTransport::OpenPolicy()), nullptr);
    b_ = std::make_unique<AmpAccountCardTransport>(
        ports_b_->Port(kAccountCardProtocolId, AmpAccountCardTransport::OpenPolicy()), nullptr);
    a_->SetTargets(PeerTargets::Itself(PeerReach::Full));
    a_->Start();
    b_->Start();
    b_->SetAnswer([](const AccountCardRequest& request, const std::string&) {
      return AccountCardReply{.key_card = KeyCard{.account_id = request.account_id,
                                                  .signing_public_key_b64 = "s",
                                                  .kem_public_key_b64 = "k",
                                                  .kem_binding_b64 = "b"}};
    });
  }

  void TearDown() override {
    if (a_) {
      a_->Stop();
    }
    if (b_) {
      b_->Stop();
    }
  }

  /** Whether an ask over `key` is answered with the card. */
  bool Answered(const std::string& key) {
    auto got = std::make_shared<std::optional<bool>>(); // an ask that outlives the wait writes here
    a_->FetchAsync(key, AccountCardRequest{.account_id = "account:bob"},
                   [got](const Roe<AccountCardReply>& reply) { *got = static_cast<bool>(reply); });
    mesh_->PumpUntil([&] { return got->has_value(); }, 2000);
    return got->value_or(false);
  }

  std::unique_ptr<mesh::test::AmpMeshHarness> mesh_;
  std::unique_ptr<PeerPorts> ports_a_;
  std::unique_ptr<PeerPorts> ports_b_;
  std::unique_ptr<AmpAccountCardTransport> a_;
  std::unique_ptr<AmpAccountCardTransport> b_;
};

// An ask opens over a link that is up, or to an address of the device's own (registered or kept), whether it is asked
// by the device or by its account.
TEST_F(CardAskTest, AnAddressOnAnothersWordIsNotDialledForACard) {
  ASSERT_TRUE(static_cast<bool>(mesh_->runtime_a->AppendEndpoint(mesh_->peer_id_b, mesh_->ma_b)));
  for (const std::string& key : {mesh_->peer_id_b, std::string("account:bob")}) {
    EXPECT_FALSE(Answered(key)) << key;
    EXPECT_FALSE(mesh_->runtime_a->IsConnected(mesh_->peer_id_b)) << key;
  }
}

TEST_F(CardAskTest, ALinkThatIsUpCarriesTheAskOfADeviceNotReachedOtherwise) {
  ASSERT_TRUE(static_cast<bool>(mesh_->runtime_a->AppendEndpoint(mesh_->peer_id_b, mesh_->ma_b)));
  mesh_->runtime_a->EnsureAssociation(mesh_->peer_id_b, [](pp::amp::LinkRoe) {});
  mesh_->PumpUntil([&] { return mesh_->runtime_a->IsConnected(mesh_->peer_id_b); }, 2000);
  ASSERT_TRUE(mesh_->runtime_a->IsConnected(mesh_->peer_id_b));
  EXPECT_TRUE(Answered(mesh_->peer_id_b));
  a_->SetTargets(PeerTargets::Itself(PeerReach::ExistingLinkOnly));
  EXPECT_TRUE(Answered(mesh_->peer_id_b)) << "outside the audience";
}

// Whoever reached the device asks again at once, from its own thread, maybe before the lane has published what it did.
TEST_F(CardAskTest, AWayIsSeenBeforeTheLaneHasPublishedIt) {
  mesh_->runtime_a->PublishLinkState();
  auto got = std::make_shared<std::optional<bool>>();
  mesh_->runtime_a->PostToIo([this, got] {
    EXPECT_TRUE(static_cast<bool>(mesh_->runtime_a->RegisterEndpoint(mesh_->peer_id_b, mesh_->ma_b)));
    std::thread([this, got] {
      EXPECT_FALSE(mesh_->runtime_a->GetLinkSnapshot(mesh_->peer_id_b).has_own_endpoint) << "not published yet";
      a_->FetchAsync(mesh_->peer_id_b, AccountCardRequest{.account_id = "account:bob"},
                     [got](const Roe<AccountCardReply>& reply) { *got = static_cast<bool>(reply); });
    }).join();
  });
  mesh_->PumpUntil([&] { return got->has_value(); }, 2000);
  EXPECT_TRUE(got->value_or(false));
}

// Whatever becomes of the node under an ask, it is answered, once: whoever asked goes on.
TEST_F(CardAskTest, AnAskIsAnsweredOnceWhenTheNodeStopsUnderIt) {
  struct Way {
    const char* name;
    std::function<void()> then;
  };
  const std::vector<Way> ways = {
      {"the node stops before the lane comes to it", [this] { mesh_->runtime_a->Stop(); }},
      {"the node stops while it is opened",
       [this] {
         mesh_->runtime_a->Pump();
         mesh_->runtime_a->Stop();
       }},
      {"the card exchange stops",
       [this] {
         a_->Stop();
         mesh_->PumpBoth();
       }},
      {"the card exchange goes",
       [this] {
         a_.reset();
         mesh_->PumpBoth();
       }},
      {"asked of a node that has stopped, which then goes",
       [this] {
         a_.reset();
         ports_a_.reset();
         mesh_->runtime_a = nullptr;
         mesh_->stack_a.reset();
       }},
  };
  for (const Way& way : ways) {
    SCOPED_TRACE(way.name);
    TearDown();
    SetUp();
    ASSERT_TRUE(static_cast<bool>(mesh_->runtime_a->RegisterEndpoint(mesh_->peer_id_b, mesh_->ma_b)));
    if (&way == &ways.back()) {
      mesh_->runtime_a->Stop();
    }
    auto answers = std::make_shared<std::vector<bool>>();
    a_->FetchAsync(mesh_->peer_id_b, AccountCardRequest{.account_id = "account:bob"},
                   [answers](const Roe<AccountCardReply>& reply) { answers->push_back(static_cast<bool>(reply)); });
    EXPECT_TRUE(answers->empty());
    way.then();
    EXPECT_EQ(*answers, std::vector<bool>{false});
  }
}

TEST_F(CardAskTest, AnAddressKeptForTheDeviceIsBookedAndDialled) {
  PeerTargets targets = PeerTargets::Itself(PeerReach::Full);
  targets.keeps_addresses = [this](const std::string& peer_id) { return peer_id == mesh_->peer_id_b; };
  targets.book_again = [this](const std::string& peer_id) {
    (void)mesh_->runtime_a->RegisterEndpoint(peer_id, mesh_->ma_b);
  };
  a_->SetTargets(std::move(targets));
  EXPECT_TRUE(Answered(mesh_->peer_id_b));
}

} // namespace
} // namespace pp::net_binding
