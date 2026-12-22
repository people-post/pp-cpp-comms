#pragma once

#include "amp/L3/TrafficClass.h"
#include "net_binding/AmpLane.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshHost.h"
#include "mesh/reachability/Reachability.h"
#include "mesh/types/AddressDisclosure.h"
#include "messaging/hub/HubNetworkOwner.h"
#include "net_binding/MeshRecordsNetwork.h"

#include <cstddef>
#include <functional>
#include <string>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * The app's mesh owner, as messaging reads it (HubNetworkOwner) with what only the binding and the app use: reaching
 * peers on the mesh (its connectivity: the records' network's ports and a card's reach to a device), Amp's transfer
 * budget (TransferWait), and the network's own state, which the app reads here and never through messaging (its mesh,
 * reachability, the probe, the last start error, the link count; records-off-network R4). It builds the records'
 * network on its mesh (MeshRecordsNetwork).
 *
 * Set on the hub before Initialize; it outlives the hub. Any thread unless noted.
 */
class HubMeshOwner : public HubNetworkOwner {
public:
  ~HubMeshOwner() override = default;

  /** The running mesh, from a start that succeeded to its release (null otherwise). */
  virtual mesh::MeshHost* Host() = 0;
  /** Who may learn our address (the session decides, the owner publishes); outlives the mesh and messaging. */
  virtual const mesh::AddressDisclosureGate& AddressDisclosure() const = 0;
  /** The mesh's reachability as last measured (empty while no mesh runs). */
  virtual mesh::ReachabilitySnapshot Reachability() const = 0;
  /** Why the last mesh start failed (empty when it did not). For Network settings. */
  virtual std::string LastError() const = 0;
  /** Probe reachability again (the settings' Retest); `try_upnp` maps the port first. No-op while no mesh runs. */
  virtual void RunReachabilityProbe(bool try_upnp) = 0;
  /** Try a UPnP port mapping (inside a probe). No-op while no mesh runs. */
  virtual void TryUpnpPortMapping() = 0;
  /**
   * The mesh's link count as its io lane last published it (the status bar's traffic popover). Never takes the io lock.
   * 0 while no mesh runs.
   */
  virtual size_t LinkCount() const = 0;
  /**
   * The app's callback when reachability was measured again, or a Node's outbound-only state lasted (the banner).
   * Set and cleared on the UI thread; nullptr clears it. Run on the UI thread or the coordinator's tick; once a clear
   * returns it never runs again.
   */
  virtual void SetOnReachabilityUpdated(std::function<void()> callback) = 0;
  /** Reaching peers on the mesh (dial registry, circuits, rendezvous): messaging reaches peers through it too. */
  virtual mesh::MeshConnectivity& Connectivity() = 0;
  /**
   * What a transfer outside the transport of class `cls` may take now (Amp's TransferBudget; pp-specs traffic-classes
   * TC010): automatic downloads wait while it says paused (a call or a live session is on). Never takes the io lock.
   * The default knows no budget: nothing is ever paused.
   */
  virtual pp::amp::TrafficBudget TransferBudget(pp::amp::TrafficClass cls) const {
    (void)cls;
    return {};
  }
  /** TransferWait: the catch-up lane's budget says paused. */
  bool AutomaticDownloadsWait() const override {
    return TransferBudget(net_binding::AmpTrafficClassOf(delivery::Lane::Catchup)).paused;
  }
  /** The records' network on this mesh: its connectivity, people-facing traffic as its disclosure gate says. */
  std::unique_ptr<RecordsNetwork> BuildRecordsNetwork(RecordsNetwork::Stores stores) override {
    return MeshRecordsNetwork(Connectivity(), &AddressDisclosure(), stores);
  }
  /** A mesh runs (Host). */
  bool Running() override { return Host() != nullptr; }
  /**
   * The mesh's advertised listen addresses (its ADP listen when it advertises none), while the published audience is
   * everyone: the directory is readable by anyone, so a narrower audience registers the PeerId only (peers reach us by
   * it through relays; allowed peers learn addresses over the control lane and call signalling; privacy Y2).
   */
  std::vector<std::string> PublishedAddresses() override;
};

} // namespace pp::net_binding
