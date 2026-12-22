#include "net_binding/HubMeshOwner.h"

#include "mesh/host/MeshHost.h"
#include "mesh/reachability/AmpObservedAddrs.h"
#include "mesh/types/AddressDisclosure.h"
#include "net_binding/types/Names.h"

namespace pp::net_binding {

std::vector<std::string> HubMeshOwner::PublishedAddresses() {
  std::vector<std::string> addresses;
  mesh::MeshHost* const mesh = Host();
  if (!mesh || !mesh::PublishesAddresses(AddressDisclosure().Snapshot()->audience)) {
    return addresses;
  }
  addresses = mesh->AdvertisedListenMultiaddrs();
  if (addresses.empty() && mesh::IsUsableAdpListen(mesh->AmpListenMultiaddr())) {
    addresses.push_back(mesh->AmpListenMultiaddr());
  }
  return addresses;
}

} // namespace pp::net_binding
