#pragma once

#include "mesh/host/MeshBootstrap.h"

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace pp::live::live_testing {

/**
 * A host's effective seeds with these configured ones and no directory, as MeshHost::EffectiveSeeds lists them, for a
 * test: each under the PeerId after its last "/p2p/" (one naming none is left out). Unlike the mesh it takes any
 * address layout, so a test keeps the addresses its traces name.
 */
inline std::function<std::vector<mesh::MeshSeed>()> ConfiguredSeeds(std::vector<std::string> multiaddrs) {
  return [multiaddrs = std::move(multiaddrs)]() {
    std::vector<mesh::MeshSeed> seeds;
    for (const std::string& ma : multiaddrs) {
      const size_t at = ma.rfind("/p2p/");
      if (at == std::string::npos || at + 5 >= ma.size()) {
        continue;
      }
      seeds.push_back({ma.substr(at + 5), ma, mesh::MeshSeedOrigin::Configured, true});
    }
    return seeds;
  };
}

} // namespace pp::live::live_testing
