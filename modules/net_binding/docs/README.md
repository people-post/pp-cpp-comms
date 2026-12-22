# net_binding — capability docs

The records' ports bound to Amp and the mesh: the one module that includes them for the records (content, delivery,
pricing, conversation, account, messaging; [projects/records-off-network](../../../projects/records-off-network/)).
The records reach peers and relays only through ports in their own words — `IDirectMessageClient`,
`IAccountCardExchange`, `IPeerReach`, `IChatHistoryPeerClient`, `IChatBlobPeerService`, core's `IRelayTransport` and
`IStoreChannelOpener`, `IRelayWatch`, `IRelayLinks`, each with its `Lane` — and this module implements them; it decides
nothing a record means.

**What it holds:**

- The records' network on the mesh (`MeshRecordsNetwork`, messaging's `RecordsNetwork` bundle): delivery's peer reach
  (`PeerAccess`: who a key names, the dial book, the address-disclosure gate, the warm marks — `PeerWarmMarks`) and the
  transports on the node's ports — direct chat (`AmpDirectChatTransport`), the account cards
  (`AmpAccountCardTransport`), chat history (`AmpChatHistoryTransport`), chat blobs (`AmpChatBlobTransport`; the two
  messaging's, `PeerTransports`) — and our node relays' links (`AmpRelayLinks`: `AmpRelayTransport`, `AmpRelayWatch`,
  `AmpStoreChannelOpener`).
- The app's mesh owner as the hub reads it (`HubMeshOwner`, over messaging's `HubNetworkOwner`): it builds the bundle
  (`BuildRecordsNetwork`) and answers the transfer budget (`TransferWait`).
- The machinery under the transports: a protocol on a node's port (`PeerPort`, `PeerPorts`; the mesh's `MeshPort` in a
  product, Amp's in the harnesses), one request and one answer on it (`PeerRpc`), the lane map to Amp's classes
  (`AmpLane`: a switch over every lane, no default, built with `-Werror=switch` / `/we4062`) and the audience map
  (`MeshAudience`). An app capability's own protocol rides `PeerPort` and `PeerRpc` too (`interface.txt`).
- The shell's ports for the mesh's status (`MessagingShellPorts`).

**How it is used:** the app links `pp_net_binding`; its mesh owner derives `HubMeshOwner`, and the hub builds the
records' network through it when messaging is built. Nothing in comms depends on it.

**Paths** (`modules/net_binding/`, included as `"net_binding/…"`): the files keep the namespaces they had
(`pp::delivery`, `pp::messaging`). `compat/` holds forwarding headers at the old include paths the app uses
(`delivery/PeerPort.h`, `delivery/PeerRpc.h`, `delivery/AmpDirectChatTransport.h`,
`messaging/hub/MessagingShellPorts.h`, `messaging/hub/HubMeshOwner.h`), on `pp_net_binding`'s include path,
deprecated, until the app's includes have moved.

**Below it:** messaging, account, conversation, pricing, delivery, content, media and the base; beside calls.

**Tests:** the transports over real Amp stacks (the mesh's test harness) and the maps, in the default run
(`pp_net_binding_test`).

This folder holds the capability's own docs: documentation lives with what it describes.
