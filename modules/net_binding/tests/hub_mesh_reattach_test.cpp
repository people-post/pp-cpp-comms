#include "messaging/hub/ConversationsHub.h"
#include "net_binding/HubMeshOwner.h"
#include "messaging/hub/ProfileData.h"
#include "messaging/hub/SessionRuntimes.h"
#include "messaging/hub/tests/InMemoryProfileStorage.h"

#include "amp/L1/Clock.h"
#include "amp/L1/OsUdpDatagramIo.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "core/base/testing/TeardownLikeTheApp.h"
#include "core/crypto/MlDsa.h"
#include "core/crypto/ProfileSecretsEngine.h"
#include "core/runtime/AppRuntimeMeshExecutors.h"
#include "crypto/PeerId.h"
#include "common/Utilities.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/testing/host_testing.h"
#include "mesh/testing/mesh_harness_support.h"

#include <gtest/gtest.h>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include "net_binding/types/Names.h"

namespace pp::net_binding {
namespace {

ProfileStorage InMemoryStorage() {
  return {.open_stores = &test::OpenInMemoryProfileStores, .open_content_index = &test::OpenInMemoryObjectIndex};
}

/**
 * The app's mesh owner, as little as the hub reads of it: a wall-clock UDP mesh on 127.0.0.1 driven by its own pump,
 * its connectivity wired as the app's (the hub's transports open on its ports).
 */
class LoopbackMeshOwner : public HubMeshOwner {
public:
  Roe<void> Start() {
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
    auto ma = pp::amp::FormatAdpMultiaddr((*stack)->LocalEndpoint(), *peer_id);
    if (!ma) {
      return Error(ma.error().message);
    }
    host_ = std::make_unique<mesh::MeshHost>(AppRuntimeMeshExecutors(), MetricsRegistry::Global());
    if (auto attached = mesh::test::AttachAmpStack(*host_, std::move(*stack), *ma, mesh::test::AttachDrive::MeshPump);
        !attached) {
      return attached.error();
    }
    mesh::MeshConnectivityDeps deps;
    deps.mesh = [host = host_.get()]() { return host; };
    connectivity_.SetDeps(std::move(deps));
    connectivity_.Wire();
    return {};
  }
  /** The app's order: after the hub let go of the mesh. */
  void Stop() {
    if (!host_) {
      return;
    }
    connectivity_.InvalidateAsyncOps();
    host_->Stop();
    connectivity_.ResetAfterMeshStop();
    connectivity_.Clear();
    host_.reset();
  }

  /** Who may learn our address, as the app's session publishes it. */
  void PublishAudience(mesh::DirectAudience audience) {
    mesh::AddressDisclosurePolicy policy;
    policy.audience = audience;
    disclosure_.Publish(std::move(policy));
  }

  mesh::MeshHost* Host() override { return host_.get(); }
  mesh::MeshConnectivity& Connectivity() override { return connectivity_; }
  const mesh::AddressDisclosureGate& AddressDisclosure() const override { return disclosure_; }
  mesh::ReachabilitySnapshot Reachability() const override { return {}; }
  std::string LastError() const override { return {}; }
  void RunReachabilityProbe(bool) override {}
  void TryUpnpPortMapping() override {}
  size_t LinkCount() const override { return 0; }
  void SetOnReachabilityUpdated(std::function<void()>) override {}

private:
  std::unique_ptr<mesh::MeshHost> host_;
  mesh::MeshConnectivity connectivity_;
  mesh::AddressDisclosureGate disclosure_;
};

/**
 * A hub on an in-memory profile with its secrets unlocked, its local stack up and a running mesh to attach to, as the
 * app's profile session has them. Run under the sanitizers, a holder still reaching a transport that went is reported.
 */
class HubMeshReattachTest : public ::testing::Test {
protected:
  HubMeshReattachTest()
      : data_dir_(std::filesystem::temp_directory_path() / ("pp_hub_mesh_reattach_" + util::GenerateUuid())) {}
  ~HubMeshReattachTest() override {
    hub_.Free();
    runtimes_.CloseProfile();
    profile_.reset();
    secrets_.Shutdown();
    mesh_.Stop(); // the mesh outlives the hub, as the app's owner does
    std::error_code ec;
    std::filesystem::remove_all(data_dir_, ec);
  }

  void SetUp() override {
    std::filesystem::create_directories(data_dir_);
    auto started = mesh_.Start();
    ASSERT_TRUE(started) << started.error().message;
    ASSERT_TRUE(secrets_.Initialize(data_dir_.string()));
    hub_->BindSecrets(secrets_);
    hub_->SetMeshOwner(&mesh_);
    auto opened = ProfileData::Open(InMemoryStorage(), data_dir_.string(), "");
    ASSERT_TRUE(opened) << opened.error().message;
    profile_ = std::move(*opened);
    runtimes_.OpenProfile(*profile_);
    auto initialized = hub_->Initialize(HubSettings{}, *profile_);
    ASSERT_TRUE(initialized) << initialized.error().message;
    ASSERT_TRUE(secrets_.Unlock(SecretText("1234")));
    auto ready = hub_->EnsureMessagingReady();
    ASSERT_TRUE(ready) << ready.error().message;
  }

  /** As the app's profile session closes: messaging lets go of the mesh first, then the hub goes. */
  void Close() {
    hub_->DetachFromMesh();
    hub_->Shutdown();
  }

  std::filesystem::path data_dir_;
  LoopbackMeshOwner mesh_;
  ProfileSecretsEngine secrets_;
  std::unique_ptr<ProfileData> profile_;
  SessionRuntimes runtimes_;
  test::TestOwner<ConversationsHub> hub_{runtimes_};
};

// A re-attach (the session's RefreshMeshCapabilities, a mesh restart) replaces the transports while the profile is
// unlocked: the profile's key reaches only the new peer blob transport, at the attach and at every lock and unlock
// after it, never the one the attach replaced.
TEST_F(HubMeshReattachTest, AReattachWhileUnlockedHandsTheProfileKeyOnlyToTheNewTransports) {
  ASSERT_TRUE(hub_->AttachToMesh());
  EXPECT_TRUE(hub_->IsMeshReady());
  ASSERT_TRUE(hub_->AttachToMesh()); // the attach hands the key out again (it is unlocked)
  EXPECT_TRUE(hub_->IsMeshReady());

  secrets_.Lock();
  ASSERT_TRUE(secrets_.Unlock(SecretText("1234")));
  Close();
}

// A stop takes the transports down while the profile is unlocked: a lock after it reaches none of them.
TEST_F(HubMeshReattachTest, ALockAfterTheMeshStoppedReachesNoTransportTheStopTookDown) {
  ASSERT_TRUE(hub_->AttachToMesh());
  hub_->DetachFromMesh();

  secrets_.Lock();
  ASSERT_TRUE(secrets_.Unlock(SecretText("1234")));
  ASSERT_TRUE(hub_->AttachToMesh()); // and the next attach hands the key to the new ones
  Close();
}

// What a registration publishes for us is the owner's to decide (records-off-network R4, the hub off the host): the
// mesh's listen address while everyone may learn it, nothing to a narrower audience, nothing once the mesh is gone.
TEST(HubMeshOwnerTest, TheOwnerPublishesItsAddressOnlyToEveryoneAndOnlyWhileItRuns) {
  LoopbackMeshOwner owner;
  EXPECT_FALSE(owner.Running());
  EXPECT_TRUE(owner.PublishedAddresses().empty()) << "no mesh";
  auto started = owner.Start();
  ASSERT_TRUE(started) << started.error().message;
  EXPECT_TRUE(owner.Running());
  for (const mesh::DirectAudience narrower :
       {mesh::DirectAudience::Contacts, mesh::DirectAudience::Friendly, mesh::DirectAudience::Nobody}) {
    owner.PublishAudience(narrower);
    EXPECT_TRUE(owner.PublishedAddresses().empty()) << static_cast<int>(narrower);
  }
  owner.PublishAudience(mesh::DirectAudience::Everyone);
  const std::vector<std::string> published = owner.PublishedAddresses();
  const std::vector<std::string> advertised = owner.Host()->AdvertisedListenMultiaddrs();
  EXPECT_EQ(published, advertised.empty() ? std::vector<std::string>{owner.Host()->AmpListenMultiaddr()} : advertised)
      << "what the mesh advertises, else its listen address";
  EXPECT_FALSE(published.empty());
  owner.Stop();
  EXPECT_FALSE(owner.Running());
  EXPECT_TRUE(owner.PublishedAddresses().empty());
}

} // namespace
} // namespace pp::net_binding
