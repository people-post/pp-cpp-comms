#include "live/hub/LivePeerProbe.h"

#include "live/hub/LiveMeshValues.h"

#include <utility>
#include "live/types/Names.h"

namespace pp::live {

LivePeerProbe::LivePeerProbe(const LivePairReachDeps& deps) : reach_(MeshReachPorts(deps)) {}

void LivePeerProbe::Probe(const std::string& peer_key, std::function<void(bool)> done) {
  mesh::PeerReachRequest request;
  request.keys = {peer_key};
  request.mode = mesh::PeerReachMode::Reach;
  request.race_circuit = true; // the circuit beside the dial from the start: the answer comes within a short budget
  (void)reach_.Ensure(std::move(request), [done = std::move(done)](mesh::PeerReachCoordinator::ReachRoe reached) {
    done(static_cast<bool>(reached));
  });
}

} // namespace pp::live
