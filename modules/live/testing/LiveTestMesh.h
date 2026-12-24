#pragma once

#include "live/hub/LiveMeshNetwork.h"
#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/host/MeshBootstrap.h"
#include "mesh/connectivity/MeshMediaRelay.h"
#include "mesh/types/AddressDisclosure.h"

#include <string>
#include <utility>
#include <vector>
#include "live/types/Names.h"

namespace pp::live::live_testing {

/**
 * A device's mesh with no host behind it, for the tests of a product's stack: the objects the mesh's owner holds, and
 * their binding's deps. What the paths reach through is what the test stands in (`LiveMeshNetwork::BindTestPath`). It
 * outlives the binding.
 */
struct LiveTestMesh {
  mesh::MeshConnectivity connectivity;
  mesh::MeshMediaRelay media_relay{connectivity};
  mesh::AddressDisclosureGate disclosure;

  /** The binding's deps: no disclosure gate (anyone may learn our address), no nodes, the relay-chosen slot its own. */
  LiveMeshNetwork::Deps Deps() {
    LiveMeshNetwork::Deps deps;
    deps.connectivity = &connectivity;
    deps.media_relay = &media_relay;
    deps.set_on_relay_chosen = LiveMeshNetwork::RelayChosenSlotOf(connectivity);
    return deps;
  }

  /** The effective seeds of a mesh with only these configured ones. */
  static std::vector<mesh::MeshSeed> SeedsOf(const std::vector<std::string>& configured) {
    return mesh::EffectiveMeshSeeds(configured, {});
  }
};

} // namespace pp::live::live_testing
