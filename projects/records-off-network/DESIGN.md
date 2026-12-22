# Records off the network — design

## The rule

A unit depends on another only when its job is stated in the other's words. Where it only needs something done (bytes
moved, a peer reached), it names its own port, in its own words, and the product binds it.

For comms that gives two halves. **Records** (content, conversation, delivery, messaging, account) say what a message,
a conversation, a contact and a relay are; they depend on the ground only: pp-cpp-core's runtime, crypto and identity.
**Realtime** (live, calls, media) carries frames among peers; live sits on the mesh. Records never know Amp or the
mesh: how bytes reach a peer is a port, bound in one place, `net_binding`.

**Requirement (step 1):** no records module includes `amp/` or mesh proper (`mesh/` outside `mesh/types/`); the
network work they need goes through ports named in records' words; one module binds them; a check holds it; the wire
does not change.

## Inventory (measured at v0.50.0)

Every non-test records file that includes `amp/` or `mesh/`, by what it is. Classes: **(i)** binding: moves to
`net_binding`; **(ii)** records logic that keeps its job and takes a port; **(iii)** the app's surface; **(iv)** the
mesh's vocabulary that records receive from pp-cpp-core's own types (contacts, the directory, relay names): it stays
until the identity step moves those words, on a named list (see [§ Vocabulary through the ground](#vocabulary-through-the-ground)).

| File | Includes (uses) | Class |
|------|-----------------|-------|
| delivery/AmpDirectChatTransport.* | ChannelPolicy (`TrafficClass::Messages`) | i |
| delivery/AmpAccountCardTransport.* | ChannelPolicy (`TrafficClass::Messages`) | i |
| delivery/AmpRelayTransport.* | ChannelPolicy (Control) | i |
| delivery/AmpRelayWatch.* | ChannelPolicy, ChannelSession (Control) | i |
| delivery/AmpStoreChannel.* | ChannelPolicy (Bulk) | i |
| delivery/AmpRelayIdentity.* | (through AmpRelayTransport) | i |
| delivery/PeerPort.* | ChannelPolicy, AmpGuest, ProtocolPort, MeshPort, MeshConnectivity, MeshReachPorts, AmpRuntime | i, and iii (on the app's interface) |
| delivery/PeerRpc.* | ChannelPolicy, ChannelSession, ProtocolPort, InboundReply, AmpGuest | i, and iii |
| delivery/hub/PeerAccess.* | MeshPorts, AddressDisclosure, MeshConfigTypes, Reachability, AmpObservedAddrs; the dial book, multiaddr ranking, warm marks, `MeshPeerLinkSnapshot` | i |
| messaging/attachments/AmpChatBlobTransport.cpp | ChannelSession, LinkIdentity, ProductChannelPolicies (Bulk) | i |
| messaging/hub/AmpChatHistoryTransport.cpp | ChannelPolicy (`TrafficClass::Background`), LinkIdentity | i |
| messaging/hub/MessagingShellPorts.* | MeshHost, RelayRuntimeStats, Reachability (the relay's load and the status bar) | i |
| messaging/hub/HubMeshOwner.h | MeshHost, MeshConnectivity, Reachability, AddressDisclosure, TrafficClass (the app implements it) | i, and iii |
| messaging/hub/ConversationsHub.* | MeshHost, MeshConnectivity, Reachability, CircuitRelayTypes, MediaRelayTypes, PeerReachSelect, AmpObservedAddrs; `AttachToMesh` builds the transports | ii (composition), and iii |
| messaging/hub/MeshDeliveryOrchestrator.* | MeshPorts, Reachability, AmpObservedAddrs; link phases, `AddressDisclosureGate` | ii |
| messaging/hub/HubPolicyPrefs.h | AddressDisclosure (`InboundAudience`) | ii |
| messaging/PeerLinkViews.h | MeshPorts (`MeshPeerLinkPhase` in a view the app reads) | iii |
| messaging/hub/ConversationsFacade.h | Reachability (`ReachabilitySnapshot`), `DirectoryHit` | iii, iv |
| messaging/hub/ContactActionDispatcher.h | `mesh/types` IDirectoryClient | iv |
| delivery/OurRelaysDirectory.h | `mesh/types` IDirectoryClient (merges our relays' directories) | iv |
| delivery/OurNodeRelays.cpp, delivery/hub/NodeRelaysWorkflow.cpp | `mesh/types` RelayNames (`NamedRelays`) | iv |
| account/hub/{ContactProfileRefresh, KnownPeople, OwnProfileIconSync, PeopleSearch}.h | `mesh/types` IDirectoryClient, DirectoryTypes | iv |

Counts: 31 files (account 4, delivery 14, messaging 13): binding 16, records logic with a port 5, the app's surface 2
more (the facade and the link view; three binding files are on it too), vocabulary through the ground 8. content,
conversation and pricing include neither today.

**Tests.** 12 test files (2980 lines) include Amp or the mesh: every `delivery/tests/amp_*_test.cpp` (account card,
direct chat with its circuit-nested and mesh-pump cases, relay transport, relay watch, store channel), `peer_rpc_test`,
`traffic_classes_test`, `hub/tests/peer_access_test`, `hub/tests/node_relay_access_test`, and messaging's
`hub/tests/amp_chat_history_service_test`. All but `traffic_classes_test` run over a real Amp (the mesh's test
harness); they move to `net_binding`'s tests and stay in the default run. `traffic_classes_test` splits: a lane per
port (records), a class per lane (`net_binding`). Records' own tests already run on in-memory fakes of the ports below
and lose nothing.

## The ports

Each is the need records have, in records' words, as small as it can be. Most exist already; step 1 adds two, gives
two more their own words, and adds the lane.

| Port | What records need | Calls and types | Bound by (`net_binding`) | Tests' fake |
|------|-------------------|-----------------|--------------------------|-------------|
| `IDirectMessageClient` (delivery/types, exists) | Hand a sealed envelope to a peer's device directly, and get envelopes sent to us | as today | `AmpDirectChatTransport` | the existing in-memory client |
| `IRelayTransport` (delivery, exists) | Ask a relay node one question and take its answer | as today | `AmpRelayTransport` | the existing fake |
| `core::IStoreChannelOpener` (pp-cpp-core, exists) | Open a byte stream to a relay's store | as today | `AmpStoreChannelOpener` | the existing fake |
| `IChatHistoryPeerClient` (messaging, exists) | Ask a peer for a thread's history, and answer such asks | as today | `AmpChatHistoryTransport` | the existing fake |
| `IChatBlobPeerService` (messaging, exists) | Push and pull a chat's file to and from a peer | as today | `AmpChatBlobTransport` | the existing fake |
| `IAccountCardExchange` (delivery, new) | Fetch a peer's account card; answer with ours | `FetchAsync(peer, request, done)`, `SetAnswer(answer)`; `AccountCardRequest` / `AccountCardReply` as today | `AmpAccountCardTransport` | new, in delivery/testing |
| `IRelayWatch` (delivery, new) | Hear that a relay holds mail for us, while we watch it | `Start()`, `Stop()`, `Watching()`; options as today without the port (relay, hints, signed body, on mail, on refused, clock) | `AmpRelayWatch` | new, in delivery/testing |
| `IPeerReach` (delivery, replaces what records read of `PeerAccess`; `PeerReach` is already delivery's enum of how a PeerId may be reached) | Whether a peer can be reached directly now and over which device's link; what happened in a direct chat; a contact's listed addresses | `Reaches(key)`, `Linked(device)`, `LinkOf(key) -> PeerLink {phase, device}`; `NoteDirectChat(peer_key, DirectChatEvent)` with `Opened` or `Exchanged` (the chat's account, or the device a copy went over: a device not on the account's card yet is not among its devices); `NoteContact(contact)` | `PeerAccess` (moved whole: the dial book, ranking, warm marks, the disclosure gate) | new, in delivery/testing |
| `Lane` (delivery/types, new) | Which lane a port's traffic takes | see [§ Lanes](#lanes) | a total map to Amp's classes | n/a |
| `Audience` (delivery/types, new) | Who may learn our address, and whose invites we take | `Everyone`, `Contacts` (the setting records keep) | mapped to the mesh's `DirectAudience` (its Friendly and Nobody read as Contacts) / `InboundAudience` (R4: its Nobody) | n/a |
| `PeerLinkPhase` (delivery/types, new: `IPeerReach` returns it) | What the chat shows of a peer's link | `Unavailable`, `Idle`, `Reaching`, `Linked` | mapped from the mesh's link phases | n/a |
| `TransferWait` (messaging, replaces `HubMeshOwner::TransferBudget`) | Whether automatic downloads wait now (a call or a live session is on) | `bool AutomaticDownloadsWait()` | Amp's `TransferBudget(Background).paused` | a bool |

**What records know about a chat, and what the binding makes of it.** Records never say "warm". Today the warm
calls come from two record events, and step 1 names those events instead:

- *A direct chat is opened, or about to be used:* a contact's chat opened (`ContactActionDispatcher.cpp:164`, `:187`;
  `MessagingContactsPorts.cpp:80`), the app back in front with a chat open (`ConversationsHub.cpp:3088`), the app's
  own call when a chat shows (`ConversationsFacade::WarmPeerForThread`), and the user's retry on a chat's link
  (`MeshDeliveryOrchestrator::RetryPeerDial`). All reach `PeerAccess::WarmByKey`: a warm mark on each device, and a
  dial ahead when the peer may be reached fully.
- *A message went or came over a direct link:* a direct message received (`MeshDeliveryOrchestrator.cpp:1019`) and a
  copy sent over a device's link (`:1792`). Both reach `PeerAccess::NotePeerActivity`: an existing mark lasts longer,
  nothing new is warmed.

So it is one call, `NoteDirectChat(account, Opened | Exchanged)`, and the binding decides what each means for the
link (start a mark and dial ahead, or extend one). The event stays because the two differ: a received message must not
start a dial on its own. The marks' 1 s expiry (`TickWarmth`, today driven by the hub's tick) becomes the binding's own
timer.

**Who an account's devices are** is records' answer, not the network's: `PeerAccess::PeerIdsOf` takes it from the
owner's `devices_of` port, which the orchestrator fills from the account-card service
(`MeshDeliveryOrchestrator.cpp:233`, `card_service_.DevicesOf`: the devices the account's kept card lists). Records
never ask the port for it. The binding adds only what the network itself learns: a PeerId named in an address it was
told (`PeerAccess::NoteAlias`, from a contact's or the directory's multiaddrs). So `IPeerReach` has no devices call;
`net_binding` takes records' `DevicesOf(account)` when it builds the bundle.

**Not records' need, so not a port:** the mesh's reachability, its probe and UPnP, its link count, its last start error,
the relays' load. They are the network's own state for the app's status and settings; the app reads them from the
mesh's owner it already holds (the hub forwarded them). See phase R4.

**`PeerPort` and `PeerRpc`** are the binding's machinery (a protocol on a port, one request and one answer), in Amp's
words; records never call them once the transports move. They move to `net_binding` whole. They are also on the app's
interface (an app capability's own protocol rides them): that include path changes in R4.

### Lanes

pp-specs traffic-classes TC001: the products name their channels' classes. Records do so through their own lane;
`net_binding` maps each lane to Amp's class. Records use four of Amp's eight classes, so the lane is not a copy:

| Lane (records' word) | What it carries | Amp's class today |
|----------------------|-----------------|-------------------|
| `Messages` | A chat's envelope, receipts, the account-card exchange | `Messages` |
| `RelayService` | A relay node's own service: its questions, quotes, the mail watch | `Control` (the control channel's default) |
| `WantedFile` | A file someone is waiting for: a chat's file, a relay store's stream | `ForegroundTransfer` (the bulk channel's default) |
| `Catchup` | History asked from a peer; what waits while a call is on | `Background` |

Each port states its lane next to its declaration; `net_binding` maps it with a switch over every lane and no default,
so a lane without a class fails the build (`-Werror=switch`, which the Linux job already sets). Audio, Interactive,
LiveVideo and Forwarded are realtime's or the relay's, never records'.

## `modules/net_binding/`

**What it is:** the one module that includes Amp and the mesh for the records. It builds the records' ports from the
running mesh and hands them over as one bundle; nothing else in it decides anything a record means.

**What moves there** (class i above): the Amp transports (direct chat, account card, relay, relay watch, store channel,
relay identity, chat history, chat blobs), `PeerPort`, `PeerRpc`, `PeerAccess`, `MessagingShellPorts`, and
`HubMeshOwner` (the app's view of its mesh owner). Their real-Amp tests move with them.

**What the app may include from it:** `interface.txt` lists `PeerPort.h`, `PeerRpc.h` and `MessagingShellPorts.h`
under `[app]`, and `HubMeshOwner.h`, the `RecordsNetwork` builder and `AmpDirectChatTransport.h` (the app's probes)
under `[composition]`; the app's include check refuses anything not listed. Forwarding headers at the five old
delivery and messaging paths stay until the app's pin of R2's release has moved its includes; any release after that
drops them, at the latest R4's removal release (PHASES R4). Since v0.53.0 `PeerPort.h` and `PeerRpc.h` are
`peer_rpc`'s (its own `interface.txt`), and their two forwarding headers are gone; three remain.

**The hubs stay composition.** `ConversationsHub::AttachToMesh` today builds the transports from the mesh. It takes
a `RecordsNetwork` bundle instead (the ports above, built by `net_binding` from the mesh owner), and `DetachFromMesh`
gives it back. `NodeRelayAccess` and `MeshDeliveryOrchestrator` take their transports from the bundle. A hub file that
must still name the mesh is binding, and moves.

**Where it sits:** above messaging and account (it implements their ports), beside calls; nothing in comms depends on
it. The app links it and builds the bundle: `cmake/PpComms.cmake` gets `PP_CAPABILITY_BELOW_net_binding` with the
records modules.

**The check.** `scripts/check/check_module_edges.py` today lets every module include the pinned libraries (common,
crypto, amp, mesh). After step 1: `amp/` and `mesh/` (outside `mesh/types/`) only in `net_binding` and `live`; `calls`
on a named allow-list of files that only shrinks (step 2 empties it); `mesh/types/` outside those only on a second
named allow-list (records' vocabulary through the ground, and media's `MediaChannel`), which also only shrinks.

### As built in R2

What building R2 changed in the plan above; the rest held.

- **The bundle is built once, by the network's owner, and owned by the orchestrator.** `RecordsNetwork`
  (messaging/hub) is the ports above plus the dial book, the warm marks' tick, the card's audience and a device's
  reach. It holds what outlives an attach (the dial book's aliases, the blob transport's content and folder), so it is
  built when messaging is built (`HubNetworkOwner::BuildRecordsNetwork`, called with the orchestrator's stores) and
  lives as `PeerAccess` and `PeerTransports` did; `AttachToMesh` / `DetachFromMesh` keep their signatures and attach
  it (`RecordsNetwork::Attach` makes the node's ports, `Detach` drops them after everything on them). With no owner
  the hub runs on `NoRecordsNetwork`, which never attaches, as an unattached `PeerAccess` did.
- **`HubMeshOwner` splits.** The hub reads `HubNetworkOwner` (messaging): the host, the disclosure gate, the status
  RO004 moves out in R4, and `BuildRecordsNetwork`. `HubMeshOwner` (net_binding) adds the connectivity and the
  transfer budget and builds `MeshRecordsNetwork`. The app's mesh owner derives `HubMeshOwner` as before and builds
  the bundle with no change of its own.
- **Our node relays got a port too:** `IRelayLinks` (delivery): a relay's link (`IRelayLink`, core's
  `IRelayTransport` its holder can cut), its store's byte streams, a mail watch, and the relays a node's link names.
  `AmpRelayLinks` makes them on a node's ports as `NodeRelayAccess::AttachMesh` did.
- **More moved than the inventory listed:** `PeerTransports` (messaging's half of the old attach), `AmpLane`,
  `MeshAudience`, `PeerWarmMarks`, and the test helper three direct-chat tests share. **`AmpRelayIdentity` stays** in
  delivery: it checks a relay's answer over core's `IRelayTransport` and names no Amp (only its name does).
- **The forwarding headers live in `net_binding/compat/`**, on `pp_net_binding`'s include path: one in delivery or
  messaging that includes `net_binding/` is an edge upward, which the module check refuses. The app's include lines
  compile unchanged once it links `pp_net_binding`; its include check sees them as net_binding's until it moves (R4).
- **Mesh proper left in messaging after R2**, for R3's list or R4 first: `HubNetworkOwner`'s host and reachability
  (RO004's status, R4) and the bundle's `LinkSnapshot` (`mesh/host/MeshPorts.h`, the chat's link view until R4's
  option (a)). The files in net_binding keep their namespaces (`pp::delivery`, `pp::messaging`) until the app has
  moved.

**Two questions from R2's review, answered:**

- *`NoteDirectChat`'s peer key* is a ground id records already hold: an Account ID (a chat's peer) or a device's id as
  core's account card names it (`AccountCardDevice::peer_id`, the PeerId a copy went over). It is a plain string from
  core's card, not a mesh-types type, so it adds nothing to RO003's list.
- *A lane at core's two ports* (`IRelayTransport`, `IStoreChannelOpener`): nothing crosses them; the lane is records'
  own word, named beside them in delivery's `Lane.h` (`kRelayTransportLane`, `kStoreChannelLane`), and the binding
  maps it to Amp's class where it makes the port (`RelayCallPolicy`, `RelayStoreChannelPolicy`). Nothing for RO003's
  list either.

## Vocabulary through the ground

pp-cpp-core's own types speak the mesh's vocabulary (`mesh/types`, the pp-cpp-mesh-types repo): a contact's
`DirectoryEndpoint` and `ContactIdKind`, the directory clients' `IDirectoryClient` and `DirectoryHit`, `NamedRelays`.
Records receive those from core: `ContactIdKind` appears in 26 records files, `DirectoryHit` in 20, mostly with no
include of their own. A records-own copy of the directory's types now would convert at every core call and stand
beside core's: the same names twice for one user. So step 1 moves Amp and mesh proper out; the vocabulary stays where
it arrives through core, its direct includes on a named list, and leaves with the identity step that moves those
words out of core and records together. What records hold of a relay's address is already opaque strings and
identity's ids.

## Wire

Unchanged: every protocol id, frame, policy and timeout stays as it is; only where its code lives moves. The lane map
reproduces today's classes exactly (a test pins each).

## Out of scope

- **Step 2:** calls reach the network only through live: hop planning and peer caps move into live's words. Designed
  with the mesh's owner first, since its shape depends on step 3.
- **Step 3:** the mesh's live, reach and media plane joining comms' live as one unit; across repos, planned with the
  mesh's owner.
- **media**'s two includes of `mesh/types/MediaChannel.h` (the engine and the video level profile): on the vocabulary
  list until step 2 decides what it is. If it is a value media and live must mean identically (a stream's kind, say),
  it stays a shared value, under whatever name and home step 2 gives it; if it is live's own word, it moves to live and
  media takes what it needs through live's port.
- **The identity step:** the directory's and contacts' words leaving `mesh/types`, in core and records together.
