#pragma once

#include "delivery/IRelayLinks.h"
#include "peer_rpc/PeerPort.h"

#include <memory>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * Node relays over Amp (IRelayLinks) on ports of one node: the relay protocol's (`/pp/rpc/relay/1.0.0`) for the calls
 * (AmpRelayTransport, RelayCallPolicy) and the watch (AmpRelayWatch, RelayWatchPolicy), the store's
 * (`/pp/relay-store/1.0.0`) for its bytes (AmpStoreChannelOpener, RelayStoreChannelPolicy). None while the node has no
 * relay port (the mesh not wired). `ports` outlives the result. Setup thread: the ports are made here.
 */
std::shared_ptr<IRelayLinks> AmpRelayLinks(PeerPorts& ports);

} // namespace pp::net_binding
