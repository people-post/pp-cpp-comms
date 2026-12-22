#pragma once
// Deprecated: the old names of net_binding/MeshRecordsNetwork.h's declarations in `pp::messaging`, for one release (records-off-network
// R4; pp-specs CS002: a module's namespace is `pp::<module>`). Write `pp::net_binding::…`. This header goes in a later
// release; nothing inside comms uses these names (scripts/check/check_module_edges.py). MeshRecordsNetwork.h includes it at its
// end, so the names are there for whoever includes MeshRecordsNetwork.h.
#include "net_binding/MeshRecordsNetwork.h"

namespace pp::messaging {
using ::pp::net_binding::MeshRecordsNetwork;
using ::pp::net_binding::RegisterDirectoryNodes;
} // namespace pp::messaging
