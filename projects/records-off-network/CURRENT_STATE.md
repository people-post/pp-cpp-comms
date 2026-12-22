# Records off the network — current state

**Updated:** 2026-12-22
**Phase:** R1, R2 and R2b released (v0.52.0); the peer RPC's own module released (v0.53.0); R3 and R4 released
(v0.54.0); the removal built on this branch (this PR). With it, the project is done.

Ordering: [PHASES.md](PHASES.md). Why: [DECISIONS.md](DECISIONS.md).

## Done

1. **R0 — the design** reviewed and merged (#114). The app's owner checked RO004, RO005 and R4: no objection; its
   reads of the network's status switch to its mesh owner, `PeerLinkPhase` touches one mapper, and the include moves
   go in one small change after R4's release.

2. **R1 — the ports, additive.** No wire change; every class pinned by a test.
   - `Lane` (delivery/types) on each port (`kLane`), and named lanes for core's relay and store ports. `AmpLane` maps
     each to Amp's class with a switch and no default, built with `-Werror=switch` (`/we4062`) whatever the warning
     options; every transport's policy takes its class from it. `traffic_classes_test` in delivery and messaging.
   - `IAccountCardExchange` (AmpAccountCardTransport; AccountCardService takes it; its first tests run on the fake).
   - `IRelayWatch` with `RelayWatchOptions` (AmpRelayWatch; NodeRelayAccess makes its watches through one factory set
     when the mesh attaches).
   - `IPeerReach`, `PeerLink`, `PeerLinkPhase`, `DirectChatEvent` (PeerAccess; the orchestrator reaches it through
     the port; `WarmPeerForThread` / `WarmPeerByKey` became `NoteChatOpened`, the facade's name stays for R4).
   - `Audience` with its mesh mapping (`MeshAudience`; AccountCardService takes `SetAudience`), and `TransferWait`
     (HubMeshOwner answers it from the catch-up lane's budget; the hub's download hold asks it).
   - Fakes in delivery/testing (account cards, relay watch, peer reach) and messaging/testing (transfer wait).

3. **R2 — `net_binding`, and the moves.** No behaviour or wire change; ctest 4446 as after R1 (89 of them now
   net_binding's), with the lab built.
   - Two edits before the moves: `IRelayLinks` (delivery) for our node relays; `RecordsNetwork` (messaging/hub), the
     bundle the orchestrator owns, built by the network's owner (`HubNetworkOwner::BuildRecordsNetwork`;
     `HubMeshOwner` builds `MeshRecordsNetwork`).
   - Two pure moves (`git mv`, include paths and CMake only): messaging's binding, then delivery's, with their tests.
   - Then `interface.txt`, `docs/README.md` and the forwarding headers (`net_binding/compat/`); the records' checks
     split out of the binding's tests (`lanes_test`, messaging's `transfer_wait_test`); the docs.
   - For the app at its next pin: link `pp_net_binding` (its mesh owner's `BuildRecordsNetwork` is there); its probes'
     CMake names `modules/delivery/AmpDirectChatTransport.cpp`, now `modules/net_binding/`; its include check sees
     the forwarding headers as net_binding's.

4. **R2b — direct chat and the card exchange held like the other transports.** No wire change.
   - `RecordsNetwork::DirectChat()` and `AccountCards()` hand out shared pointers; `PeerAccess` holds both under one
     mutex, and a detach takes them out and stops them outside it. A stopped transport is an empty shell: a send is
     answered "detached" (`NotStarted`), a card fetch "account card: detached", and its handlers are cleared.
   - The long-lived holders keep a weak or a getter's shared pointer (`AccountCardService`, `DeliveryOutbox`,
     `ControlLane`, `DeliveryHost`); a send holds the transport to its end.
   - What PeerAccess hands out that calls back into it (the targets' hooks, the inbound handler) is bound to the
     attach (`pp::Lifetime`): Detach makes it a no-op and waits for a call in progress on another thread, so once
     Detach returns the owner may let PeerAccess and its ports go (a send or a Serve that copied a hook before the
     stop). Before, nothing waited for such a call between the mesh's stop and the orchestrator's end.
   - Tests: a send and a card fetch held across a detach are answered "detached"; a hook call in progress holds Detach
     until it ends, and the hooks answer nothing after; four sending threads against 200
     attach and detach rounds, also run under the thread sanitizer (no report).
   - A transport's handler (the inbound handler, the card answer) is set under the lock its Stop takes: a set racing
     a stop either is cleared by it or does nothing.
   - The UI's reads keep off the io lane, now checked here (`transport_source_rules_test`): a chat's link read through
     the guest, warming on the lane, a queued prefetch checking its wiring, a contact's registration reading no link
     state, the status bar's ports.
   - For the app at its next pin: link `pp_net_binding`. The orchestrator's `WarmPeerForThread` is `NoteChatOpened`,
     `WarmPeerByKey` is `NoteDirectChatOpened`, and `Peers().RegisterNodeEndpoints(nodes)` is
     `RegisterDirectoryNodes(Network(), nodes)` (`net_binding/MeshRecordsNetwork.h`: the network's side, ranked there;
     no record registers a node, so it is not the records' port: the first piece of R4's app network surface). Its
     source checks of the moved files (`peer_link_io_lock_wiring_test`'s three, `send_path_io_lock_wiring_test`'s
     contact registration, `statusbar_io_lock_wiring_test`'s ports) are this repository's now and drop there.
5. **The peer RPC's module** (v0.53.0, #120): `PeerPort` and `PeerRpc` in `peer_rpc`, below messaging; a consumer that
   builds only what it uses found that `net_binding` raised their floor to messaging. No forwarding headers.
6. **R3 — the check** (v0.54.0): Amp and the mesh only in the binding modules (`net_binding`, `peer_rpc`, `live`);
   everything else on `scripts/check/network_includes.txt`, three lists that only shrink, never a fourth. Each
   module's floor is what its files need: a module configured alone links only what is below it
   (`scripts/check/check_module_floors.sh`, a lint step). Five unused mesh includes gone first.
   `NotifyThreadChanged` posts to the UI thread like an edit's and a delete's notification.
7. **R4 — the app's surface** (v0.54.0). No wire change.
   - The link view, option (a): `PeerLinkPhase::Waiting` (a reach failed; asking again tries now) and
     `PeerLink::carried`. `ThreadPeerLinkView` is built from the records' `PeerLink` alone (`PeerLinkViewOf`).
     `RecordsNetwork::LinkSnapshot` is gone, and so is the mesh include of the link views.
   - The hub off the host: `HubNetworkOwner::Running()` and `PublishedAddresses()`, both answered by
     `HubMeshOwner`. `Host()` and `ConversationsHub::Mesh()` are deprecated and leave together.
   - The network's state leaves the facade, deprecated by doc comment and each naming what to read instead. The
     thread-changed callback is read under a lock on every path (the two items from #122's review).
   - The namespaces: `pp::peer_rpc` and `pp::net_binding` (CS002). The old names stay one release in
     `<module>/deprecated/`, and `check_module_edges.py` keeps them out of comms.
   - For the app at its pin (nothing it builds today breaks: its main at v0.53.1 builds whole against this branch):
     - `ThreadPeerLinkView` loses `phase`, `backoff_seconds`, `has_direct_endpoint` and `carrier_backed` (it read
       none of them); `detail` is always empty.
     - A mapper of `PeerLinkPhase` gets `Waiting`.
     - Read the mesh owner, not the facade or the hub: `Reachability`, `RunReachabilityProbe`,
       `TryUpnpPortMapping`, `LastError`, `LinkCount`, `SetOnReachabilityUpdated`, and `Host()` for `Mesh()`.
     - Build the status bar's ports with `MakeMessagingShellPorts(hub, owner)`.
     - Call `NoteChatOpened` for `WarmPeerForThread`, and `NoteRetryAsked` for `RetryPeerDial`. The retry now
       dials past the backoff (before, it waited it out like an opened chat).
     - `detail` is empty: each failed dial is a warning in the mesh's link log, the same log the app writes
       (`link DialFailed key=… peer=<PeerId> … reason=<reason>`).
     - Write `peer_rpc::PeerPorts` (and the rest of `PeerPort.h` and `PeerRpc.h`) for `delivery::…`, and
       `net_binding::HubMeshOwner`, `MessagingShellPorts`, `MeshRecordsNetwork` and `AmpDirectChatTransport` for
       `messaging::…` and `delivery::…`.
     - Include paths do not change in R4. The three forwarding headers in `net_binding/compat/` go in the release
       after the app's pin of R2's release has merged.
8. **The removal** (this PR), after the app's batch with v0.54.0 merged, using none of it. No wire change.
   - Gone: both `deprecated/` folders and their six include lines; `net_binding/compat/` and its include path; the
     facade's and the hub's network status, `WarmPeerForThread`, `RetryPeerDial`, the hub-only
     `MakeMessagingShellPorts`, `ConversationsHub::Mesh()` and `MeshLinkCount()`, the hub's
     `SetOnReachabilityUpdated`, `ThreadPeerLinkView::detail`.
   - `HubNetworkOwner` is what messaging reads: `BuildRecordsNetwork`, `Running`, `PublishedAddresses` (and
     `TransferWait`). The network's state is declared on `HubMeshOwner`. The app's mesh owner already implements all
     of it, so the app's code does not change.
   - The records' modules include no Amp and no mesh proper: `[records]` closed empty and left the list file.

## What R1 changed in the design

- The port is `IPeerReach`: `PeerReach` is already delivery's enum (Full / ExistingLinkOnly), on about 20 lines.
- `PeerLinkPhase` lives in delivery/types, since delivery's port returns it.
- `NoteDirectChat` takes a peer key, not only an account: a copy exchanged over a device's link marks that device,
  and a device not on the account's card yet is not among the account's devices.
- `IRelayTransport` and `IStoreChannelOpener` are core's: their lanes are named constants in delivery's `Lane.h`.

## What R2 changed in the design

See [DESIGN § As built in R2](DESIGN.md#as-built-in-r2): the bundle built once by the owner and owned by the
orchestrator; `HubMeshOwner` over messaging's `HubNetworkOwner`; `IRelayLinks`; `PeerTransports`, `AmpLane`,
`MeshAudience` and `PeerWarmMarks` moved too, `AmpRelayIdentity` stayed; the forwarding headers in
`net_binding/compat/`; the mesh proper still in messaging for R3 or R4.

## Settled for R4

Both open points of R1 were accepted in R2's review (PHASES R4): records' `Audience` stays two values and the binding
maps the network's setting to it; the link view takes option (a) (`Waiting`, a retry asked on the same port,
`PeerLink::carried`).

Both items from the review of v0.53.1 (#122) are built in R4's facade work: the `SetOnThreadChanged` doc says that
unwiring does not stop a call already posted, and the callback is read under a lock on every path.
