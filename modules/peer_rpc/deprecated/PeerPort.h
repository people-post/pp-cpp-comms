#pragma once
// Deprecated: the old names of peer_rpc/PeerPort.h's declarations in `pp::delivery`, for one release (records-off-network
// R4; pp-specs CS002: a module's namespace is `pp::<module>`). Write `pp::peer_rpc::…`. This header goes in a later
// release; nothing inside comms uses these names (scripts/check/check_module_edges.py). PeerPort.h includes it at its
// end, so the names are there for whoever includes PeerPort.h.
#include "peer_rpc/PeerPort.h"

namespace pp::delivery {
using PeerReach = ::pp::peer_rpc::PeerReach;
using PeerPort = ::pp::peer_rpc::PeerPort;
using PeerPorts = ::pp::peer_rpc::PeerPorts;
using ::pp::peer_rpc::AmpPeerPorts;
using ::pp::peer_rpc::MeshPeerPorts;
using PeerTargets = ::pp::peer_rpc::PeerTargets;
} // namespace pp::delivery
