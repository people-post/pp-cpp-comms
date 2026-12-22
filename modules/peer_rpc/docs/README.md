# peer_rpc — capability docs

A protocol on a node's port and one request and one answer on it, on Amp and the mesh: the machinery the records'
transports ride (`net_binding`) and an app capability's own protocol may ride too.

**What it holds:**

- `PeerPort`, `PeerPorts`: the node's protocol ports a peer protocol serves and opens on (the mesh's `MeshPort` in a
  product, Amp's in the harnesses), with the guest view a lane publishes (`PeerTargets::Pick`).
- `PeerRpc` (`AskPeer`, `PeerRpcServer`): one request and one answer on a port.

**Why a module of its own** (since v0.53.0; before that in `net_binding`, and before records-off-network R2 in
`delivery`): its files need delivery's names, Amp and the mesh, nothing of the records above delivery. In
`net_binding`, which links the messaging hub, a consumer of the peer RPC alone built messaging too. A module's floor is
what its files need.

**Paths** (`modules/peer_rpc/`, included as `"peer_rpc/…"`): the files keep the namespace they had (`pp::delivery`).
`interface.txt` lists both headers for the app. The old paths `delivery/PeerPort.h` and `delivery/PeerRpc.h` forward
here from `net_binding`'s `compat/`, deprecated, until the app's includes have moved.

**Below it:** delivery, content and the base; Amp and the mesh.

**Tests:** a request and its answer over real Amp stacks (the mesh's test harness), in the default run
(`pp_peer_rpc_test`).

This folder holds the capability's own docs: documentation lives with what it describes.
