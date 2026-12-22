#pragma once
// Deprecated: the old names of net_binding/MessagingShellPorts.h's declarations in `pp::messaging`, for one release (records-off-network
// R4; pp-specs CS002: a module's namespace is `pp::<module>`). Write `pp::net_binding::…`. This header goes in a later
// release; nothing inside comms uses these names (scripts/check/check_module_edges.py). MessagingShellPorts.h includes it at its
// end, so the names are there for whoever includes MessagingShellPorts.h.
#include "net_binding/MessagingShellPorts.h"

namespace pp::messaging {
using MeshTrafficTotals = ::pp::net_binding::MeshTrafficTotals;
using MeshTrafficRates = ::pp::net_binding::MeshTrafficRates;
using ::pp::net_binding::MeshTrafficRatesBetween;
using MeshTrafficSampler = ::pp::net_binding::MeshTrafficSampler;
using MeshTrafficView = ::pp::net_binding::MeshTrafficView;
using RelayPollHealth = ::pp::net_binding::RelayPollHealth;
using StatusbarFacts = ::pp::net_binding::StatusbarFacts;
using MessagingShellPorts = ::pp::net_binding::MessagingShellPorts;
using MessagingShellPortsDeps = ::pp::net_binding::MessagingShellPortsDeps;
using ::pp::net_binding::CollectMeshTrafficTotals;
using ::pp::net_binding::CollectRelayRuntimeStats;
using ::pp::net_binding::MakeMessagingShellPorts;
} // namespace pp::messaging
