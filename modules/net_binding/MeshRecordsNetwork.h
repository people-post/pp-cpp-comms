#pragma once

#include "messaging/hub/RecordsNetwork.h"

#include "mesh/connectivity/MeshConnectivity.h"
#include "mesh/types/AddressDisclosure.h"
#include "mesh/types/MeshConfigTypes.h"

#include <memory>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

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

/**
 * The mesh's directory nodes into `network`'s dial book, each under its PeerId with its addresses ranked for this device
 * (ForEachRankedNode). For the app's mesh session, which knows the directory; no record registers a node, so this is
 * the network's side, not the records' port (the first piece of the app's network surface, R4).
 */
void RegisterDirectoryNodes(RecordsNetwork& network, const std::vector<mesh::MeshDirectoryNode>& nodes);

} // namespace pp::net_binding

#include "net_binding/deprecated/MeshRecordsNetwork.h" // the old names, one release
