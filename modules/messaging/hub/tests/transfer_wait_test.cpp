#include "messaging/hub/HubMeshOwner.h"
#include "messaging/testing/FakeTransferWait.h"

#include "amp/L3/TrafficClass.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <functional>
#include <string>

// Automatic downloads wait while the catch-up lane's budget is paused (a call or a live session on; pp-specs
// traffic-classes TC010): the mesh owner answers TransferWait from Amp's Background budget, as the hub read it before.

namespace pp::messaging {
namespace {

/** A mesh owner whose only answer is a budget; nothing else of it is read here. */
class BudgetOnlyOwner final : public HubMeshOwner {
public:
  bool paused = false;
  mutable pp::amp::TrafficClass asked = pp::amp::TrafficClass::Control;

  pp::amp::TrafficBudget TransferBudget(pp::amp::TrafficClass cls) const override {
    asked = cls;
    return pp::amp::TrafficBudget{.paused = paused};
  }
  mesh::MeshHost* Host() override { return nullptr; }
  mesh::MeshConnectivity& Connectivity() override { std::abort(); }
  const mesh::AddressDisclosureGate& AddressDisclosure() const override { return gate_; }
  mesh::ReachabilitySnapshot Reachability() const override { return {}; }
  std::string LastError() const override { return {}; }
  void RunReachabilityProbe(bool) override {}
  void TryUpnpPortMapping() override {}
  size_t LinkCount() const override { return 0; }
  void SetOnReachabilityUpdated(std::function<void()>) override {}

private:
  mesh::AddressDisclosureGate gate_;
};

TEST(TransferWaitTest, DownloadsWaitWhileTheCatchUpLanesBudgetIsPaused) {
  BudgetOnlyOwner owner;
  const TransferWait& wait = owner;
  EXPECT_FALSE(wait.AutomaticDownloadsWait());
  owner.paused = true;
  EXPECT_TRUE(wait.AutomaticDownloadsWait());
  EXPECT_EQ(owner.asked, pp::amp::TrafficClass::Background);
}

TEST(TransferWaitTest, TheFakeIsABool) {
  FakeTransferWait wait;
  EXPECT_FALSE(wait.AutomaticDownloadsWait());
  wait.wait = true;
  EXPECT_TRUE(wait.AutomaticDownloadsWait());
}

} // namespace
} // namespace pp::messaging
