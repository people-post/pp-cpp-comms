#pragma once
// Deprecated: the old names of net_binding/AmpDirectChatTransport.h's declarations in `pp::delivery`, for one release (records-off-network
// R4; pp-specs CS002: a module's namespace is `pp::<module>`). Write `pp::net_binding::…`. This header goes in a later
// release; nothing inside comms uses these names (scripts/check/check_module_edges.py). AmpDirectChatTransport.h includes it at its
// end, so the names are there for whoever includes AmpDirectChatTransport.h.
#include "net_binding/AmpDirectChatTransport.h"

namespace pp::delivery {
using AmpDirectChatTransport = ::pp::net_binding::AmpDirectChatTransport;
} // namespace pp::delivery
