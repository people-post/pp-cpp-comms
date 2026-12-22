#pragma once

#include "messaging/hub/RecordsNetwork.h"

#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/types/AddressDisclosure.h"

#include <memory>
#include "messaging/types/Names.h"

namespace pp::messaging {

/**
 * The records' network on the mesh (RecordsNetwork): delivery's PeerAccess (direct chat, the account cards, the dial
 * book, the warm marks) and messaging's PeerTransports (chat history, chat blobs) on the node's ports of
 * `connectivity` (MeshPeerPorts, new at each attach: a rewire detaches the ports of the last one), our node relays'
 * links on the same node (AmpRelayLinks), people-facing traffic reached as `gate` says (none: everyone fully).
 * `connectivity` and `gate` outlive the result.
 */
std::unique_ptr<RecordsNetwork> MeshRecordsNetwork(mesh::MeshConnectivity& connectivity,
                                                   const mesh::AddressDisclosureGate* gate,
                                                   RecordsNetwork::Stores stores);

} // namespace pp::messaging
