#pragma once

#include "amp/L3/TrafficClass.h"
#include "net_binding/AmpLane.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "messaging/hub/HubNetworkOwner.h"
#include "net_binding/MeshRecordsNetwork.h"

#include <cstddef>
#include <functional>
#include <string>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * The app's mesh owner, as messaging reads it (HubNetworkOwner) with what only the binding uses: reaching peers on the
 * mesh (its connectivity: the records' network's ports and a card's reach to a device) and Amp's transfer budget
 * (TransferWait). It builds the records' network on its mesh (MeshRecordsNetwork).
 *
 * Set on the hub before Initialize; it outlives the hub. Any thread unless noted.
 */
class HubMeshOwner : public HubNetworkOwner {
public:
  ~HubMeshOwner() override = default;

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

#include "net_binding/deprecated/HubMeshOwner.h" // the old names, one release
