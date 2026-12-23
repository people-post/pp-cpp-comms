#pragma once

#include "live/hub/LiveConnectDiag.h"
#include "mesh/reach/MeshReachPorts.h"

#include "common/SerialExecutor.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * What a pair reaches its peer through (calls-through-live C2): the mesh's dial registry and circuit reach (not owned),
 * the lane they run on, and what the reach and its Diag lines read of this device. Made where the mesh is wired and
 * handed on whole: a product passes it, and reads nothing of it but `IsUsable`. Empty: no mesh, every reach fails at
 * once.
 */
struct LivePairReachDeps {
  mesh::IDialRegistry* dial = nullptr;
  mesh::ICircuitHopReach* circuit_reach = nullptr;
  /** Where reach runs: the mesh's io lane (a test's lane on the test path). */
  std::shared_ptr<pp::SerialExecutor> lane;
  /** This node's listen multiaddrs, read on the lane (reach dials a same-LAN peer before the seed park). */
  std::function<std::vector<std::string>()> local_listen_addrs;
  /** The lane's clock, in ms (null: the wall clock); a test with a manual lane passes that lane's. */
  std::function<int64_t()> now_ms;
  /** Wait for a bootstrap seed to be connected before a circuit or a punch (H010); null: no wait. */
  std::function<void(std::function<void(bool parked)> done, int timeout_ms)> seed_park_await;
  /** Read by the connect sequence's Diag lines on the owner (this device and the mesh as it stands). */
  LiveConnectEnvProbe diag_env;

  bool IsUsable() const { return dial != nullptr; }
};

} // namespace pp::live
