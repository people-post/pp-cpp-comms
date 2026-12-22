# Records off the network — phases

Ordering only; status lives in [CURRENT_STATE.md](CURRENT_STATE.md). Design: [DESIGN.md](DESIGN.md). One project,
one branch, a commit per step; draft until done. No wire change in any phase; each runs the full ctest and the lab.

## R0 — The design reviewed

- [x] The design and RO001–RO006 reviewed; the open points settled.

## R1 — The ports, additive

- [x] `Lane` and each port's lane; the lane-to-class map with its build check, and a test pinning today's classes.
- [x] `IAccountCardExchange`, `IRelayWatch`, `IPeerReach` (its chat events instead of warm marks; records' devices as
      an input), `Audience`, `PeerLinkPhase`, `TransferWait`, with fakes in the modules' testing kits.
- [x] The existing transports implement the new ports; the records' users move to them. Nothing moves yet.

**Size:** about 350 new lines and 200 of fakes; about 300 changed where records call the transports today.

## R2 — `net_binding`, and the moves

- [x] The module, its build target and its place in `cmake/PpComms.cmake` (the top of the default build).
- [x] The Amp transports, `PeerPort`, `PeerRpc`, `PeerAccess`, `MessagingShellPorts` and `HubMeshOwner` move; the
      `RecordsNetwork` bundle; `NodeRelayAccess` and the orchestrator take their transports from it. As built: the
      orchestrator owns the bundle from its construction, built by the network's owner; `AttachToMesh` /
      `DetachFromMesh` keep their signatures and attach it ([DESIGN § As built in R2](DESIGN.md#as-built-in-r2)).
- [x] The 11 real-network test files move with them, in the default run; `traffic_classes_test` splits.
- [x] Forwarding headers at the old include paths for what the app includes (`PeerPort.h`, `PeerRpc.h`,
      `HubMeshOwner.h`, and `AmpDirectChatTransport.h`, `MessagingShellPorts.h`), deprecated by their doc comments;
      in `net_binding/compat/`.
- [x] `net_binding`'s `interface.txt`: `PeerPort.h`, `PeerRpc.h` and `MessagingShellPorts.h` under `[app]`;
      `HubMeshOwner.h`, the `RecordsNetwork` bundle's builder and `AmpDirectChatTransport.h` (the app's probes) under
      `[composition]` (the app's include check refuses a header not listed).

**Size:** about 3,300 lines of code and 3,000 of tests moved; about 250 new or changed (the bundle, the hubs' wiring).
As built: 4,400 lines of code and 3,400 of tests moved (53 renames at 91–100 % similarity: only include paths
changed); about 650 new or changed lines of code before the moves (the relay links port 180, the bundle and the
owner's split 470), and 170 of docs, forwarding headers and the tests' split after them.

## R2b — Direct chat and the card exchange held like the other transports

Review of R2 (2026-12-22): `RecordsNetwork::DirectChat()` and `AccountCards()` are still raw pointers, "null while
detached", and a send takes `DirectChat()` from a getter at each send (`DeliveryHost`) on its own thread while a detach
resets the transport on the setup thread. Nothing makes that safe; it was so on main before this project too.

- [x] Both take the transports' rule from #118 (`PeerTransports`): the bundle hands them out shared, a long-lived
      holder (the card service, the outbox's getter) keeps a weak one, a call holds a shared one to its end, and a
      detach stops them: an empty shell that answers "detached" and touches nothing.
- [x] Tests: a send holding direct chat across a detach is answered "detached"; a card fetch the same; sends racing
      attach and detach on other threads (run under the thread sanitizer too).

Lands before R3.

## R3 — The check

- [x] `check_module_edges.py`: `amp/` and mesh proper only in `net_binding` and `live`; calls' files on a list that
      only shrinks; `mesh/types/` outside those on a second list that only shrinks; a third list that only shrinks for
      the hub's files that still include mesh proper (`messaging/hub`: `MeshHost.h`, `Reachability.h`,
      `PeerReachSelect.h`, the circuit and media relay types, about 20 include lines), each entry naming the R4 item
      that removes it. The check lands now and guards what R2 won; R4 empties the third list. Built: the lists are
      `scripts/check/network_includes.txt`, by files as planned and by entries (a file and one include):
      `[calls]` 24 files, 37 entries; `[mesh-types]` 33 files, 37 entries; `[records]` 8 files, 13 entries. The
      binding modules are `net_binding`, `peer_rpc` and `live`.

**Size:** about 80 lines (the check and its three lists).

**As measured at v0.52.0** (design for this step, before the code):

- Outside `net_binding` and `live`, 32 files include `amp/` or mesh proper: 24 in calls (the first list; calls off
  the network is a later project, not this one) and 8 in messaging (the third list, below). 33 include `mesh/types/`
  (account 4, calls 13, delivery 3, media 9, messaging 4: the second list).
- Five mesh includes in the hub name nothing their file uses (`CircuitRelayTypes.h` in `ConversationsHub.h` and
  `.cpp`, `MediaRelayTypes.h` and `PeerReachSelect.h` in `ConversationsHub.cpp`, `AmpObservedAddrs.h` in
  `MeshDeliveryOrchestrator.cpp`): they go first, in their own commit, and never reach a list.
- The third list, each entry with the item that empties it; each entry is a file and the include it is listed for,
  so "take it off the list" fires on the exact line:

  | File | Mesh proper it uses | Removed by |
  |---|---|---|
  | `messaging/PeerLinkViews.h`, `messaging/hub/RecordsNetwork.h`, `messaging/hub/MeshDeliveryOrchestrator.h` | `MeshPorts.h` (`MeshPeerLinkSnapshot`, the phase) | R4 link view (a): `LinkSnapshot` → `PeerLink` |
  | `messaging/hub/MeshDeliveryOrchestrator.cpp` | the link snapshot; the reachability snapshot | R4 link view (a); R4 facade network status |
  | `messaging/hub/ConversationsFacade.h` | `Reachability.h` (`ReachabilitySnapshot`) | R4 facade network status |
  | `messaging/hub/HubNetworkOwner.h`, `messaging/hub/ConversationsHub.h`, `messaging/hub/ConversationsHub.cpp` | `MeshHost.h` (`Host()`, `Mesh()`), `AmpObservedAddrs.h` (the ADP listen), `Reachability.h` | R4 the hub off the host (new, below); R4 facade network status |

- A check that a list only shrinks: an entry whose file no longer includes what it is listed for fails the check
  ("take it off the list"), as does a file not on a list that includes something only listed files may.

**A module's floor is what its files need** (decided 2026-12-22). The peer RPC (`PeerPort`, `PeerRpc`) showed why:
R2 moved it into `net_binding`, which links the messaging hub, though its files need only delivery's names, Amp and
the mesh; a consumer building only the modules it uses then had to build messaging to have it, and found that in its
own CI, not in ours.

- [x] `peer_rpc`: the peer RPC in a module of its own below messaging (below it: base, people, payment, net, content,
      delivery), allowed `amp/` and mesh proper like `net_binding`, which uses it. Released alone (v0.53.0), with no
      forwarding headers: nothing had pinned v0.52.0, and the app moves its includes in the same pin.
- [x] The check holds the floor: comms' CI fails when a module's link closure leaves its declared below-list
      (`PP_CAPABILITY_BELOW_<module>`). Built as the smaller of the two: `cmake/PpComms.cmake` refuses a `pp_*` name a
      module's target links that is no target when the module is added, and `scripts/check/check_module_floors.sh`
      (in the lint job) configures each module alone, so a link to a module not below it fails there.
- [x] No fourth list, ever: a new file that needs `amp/` or mesh proper goes into a binding module (`net_binding`,
      `peer_rpc`, `live`), or the design changes first. The check's header says so.

## R4 — The app's surface

Accepted for R4 (review of R2, 2026-12-22), not built yet:

- **Audience.** Records ask one question, "may a stranger have our card": `Audience { Everyone, Contacts }`. The
  four-value setting is the network's, and the live invite's audience stays live's. The binding maps the setting to
  the records' answer with a switch and no default; a test pins today's answer for each of the four values; records
  never cache the answer past a setting change (the bundle's `CardAudience` is read at each ask).
- **The link view, option (a).** `PeerLinkPhase` gains `Waiting` ("not trying now; can be asked to try now"; no
  timer, count or reason crosses). A retry is an ask on the same port in records' words ("try to reach this peer
  now"). `PeerLink` gets a bool `carried` ("goes through another node"); routing never branches on it.
  `RecordsNetwork::LinkSnapshot` (today `mesh::MeshPeerLinkSnapshot`, which brings `mesh/host/MeshPorts.h` into every
  record module that includes the bundle) returns this `PeerLink`, and the chat's link view is made from it.

- [x] **The link view (a), built.** `PeerLinkPhase::Waiting` and `PeerLink::carried`; the binding maps a backoff to
      Waiting and a carrier-backed link to carried. `RecordsNetwork::LinkSnapshot` is gone: the chat's view is
      `PeerLinkViewOf(Reach().LinkOf(peer), relay)` (messaging's `PeerLinkViews.h`, one test per phase). The retry
      is its own event, `DirectChatEvent::RetryAsked`: the binding dials past the backoff (`PeerPorts::TryNow` clears
      it first; a test on two Amp nodes fails without the clear). Before, the retry was the same call as an opened
      chat, which keeps to the backoff, so a tap while `Waiting` dialed nothing. `ThreadPeerLinkView` loses its four network-worded fields
      (`phase`, `backoff_seconds`, `has_direct_endpoint`, `carrier_backed`: the app reads none of them), and `detail`
      stays one release, deprecated and always empty (the network logs its own failures). `mesh/host/MeshPorts.h`
      leaves the records: five entries off the `[records]` list.

- [x] The facade's network status (reachability, probe, UPnP, link count, last error, relay load), its warm and retry
      dial calls, and its mesh types (`ReachabilitySnapshot`, `MeshPeerLinkPhase`, the audiences) deprecated by doc
      comments, with the records' words beside them (RO004, RO005: an opened chat, the link phase, the audience).
- [x] The facade's `SetOnReachabilityUpdated` deprecated, its comment pointing to the mesh owner's own
      `HubMeshOwner::SetOnReachabilityUpdated` (in `net_binding`), which the app's mesh owner fires itself; the hub
      only forwarded it. `SetOnLinkStateChanged` stays: the status line's state (`LinkStatus::State`) is already
      delivery's word, and a peer's link is `PeerLinkPhase` (RO005).
      Built: deprecated by doc comment on the facade (`Reachability`, `RunReachabilityProbe`, `TryUpnpPortMapping`,
      `LastMeshError`, `WarmPeerForThread`, `RetryPeerDial`) and the hub (the same four, `MeshLinkCount`,
      `SetOnReachabilityUpdated`), each naming what to read instead. Records' words beside them: the facade's
      `NoteChatOpened` (an opened chat) and `NoteRetryAsked` (the link view's retry). The status bar's ports get a builder that reads the
      mesh owner (`MakeMessagingShellPorts(hub, owner)`); the hub-only one is deprecated. The relay load already came
      from the mesh in the binding. Also from the review of v0.53.1: the thread-changed callback is read under a lock
      on every path, and its doc says an unwire does not stop a call already posted.
- [x] **The hub off the host** (found measuring R3): the hub reaches `mesh::MeshHost` through
      `HubNetworkOwner::Host()` for two things only, whether the mesh runs (attach, the relay registration's wait)
      and the listen addresses it publishes with a relay registration (`AdvertisedListenMultiaddrs`, the ADP listen,
      `PublishesAddresses(audience)`). Both become the owner port's, in records' words (`Running()`,
      `PublishedAddresses()`: the binding decides from the audience), and `Host()` leaves the port.
      `PublishedAddresses()` hands the hub opaque texts it passes on; the hub never parses one. If the registration's
      wait would poll `Running()`, the owner tells the hub once instead (the wait ends on an event, no timer in the
      records). `ConversationsHub::Mesh()` is deprecated by doc comment (the app reads its mesh owner; the shell ports in
      `net_binding` read the owner too).
      Built: `HubNetworkOwner::Running()` and `PublishedAddresses()`, both answered by net_binding's `HubMeshOwner` (so
      the app's owner, which derives from it, needs no change); the hub's four "does the mesh run" reads and the
      registration's addresses go through them, and `AmpObservedAddrs.h` leaves the hub. The registration reads the
      addresses when it registers: there was no wait to turn into an event. `Host()` stays on the port one release,
      deprecated by doc comment, because the deprecated `ConversationsHub::Mesh()` returns it; both leave together. A
      source rule pins that the hub reads the host for `Mesh()` alone.
- [x] The app told what to read instead and which include paths changed (`PeerPort.h`, `PeerRpc.h` from
      `peer_rpc` since v0.53.0, listed in its `interface.txt`); the release and its pin order lined up.
      Done: the list is CURRENT_STATE's (R4, "for the app at its pin"); the app's main builds whole against this
      branch. The app pins v0.54.0 in its next batch of pin moves and moves its calls there; nothing in R4 needs it
      sooner. Its review asked two things: the retry (now a dial past the backoff, above) and where a failed dial's
      reason goes (the mesh's link log).
- [x] **The namespaces follow their modules at R4's cut** (decided 2026-12-22, CS002: `pp::<module>` is the module's
      namespace): `peer_rpc`'s files leave `pp::delivery` for `pp::peer_rpc`, `net_binding`'s leave `pp::delivery`
      and `pp::messaging` for `pp::net_binding`; no exception is written. The old names live on as aliases for exactly
      one release, all of them in one header per old namespace (not spread through the files), so their removal is
      deleting those headers at the same point as the three forwarding headers. Nothing inside comms uses an alias
      from the release that adds them (the source rules check it). The rename is one scripted commit with no hand
      edits mixed in.
      Built: `scripts/dev/rename_binding_namespaces.py`, run once (deleted with the aliases; it is in the history);
      its commit has no hand edits. Before it, one hand
      commit moved two forward declarations of other modules' classes out of the renamed blocks. Each module has its
      `types/Names.h`, and the qualified names that moved take their new namespace. The aliases sit in one header per
      public header, `<module>/deprecated/<Header>.h` (six), each included at the end of its own header, and not one
      per old namespace: two public headers sharing one alias header would include each other, and the first to
      finish would see the other's names undeclared. Removal is still deleting one folder per module and six include
      lines. `check_module_edges.py` fails on an old name written anywhere in `modules/` and on an include of a
      `deprecated/` header by any file but its own header. An old name read unqualified needs its header, and the
      modules of the old namespaces sit below the ones that declare the names, so they cannot include it.
- [x] **One removal step, in one release, after the app has moved** (its pin of v0.54.0 and its calls' move, in the
      same pins batch). Together:
      - the old names: both `deprecated/` folders (`peer_rpc/deprecated/`, `net_binding/deprecated/`) and the include
        line at the end of each of the six public headers;
      - the three forwarding headers left in `net_binding/compat/` (`delivery/AmpDirectChatTransport.h`,
        `messaging/hub/MessagingShellPorts.h`, `messaging/hub/HubMeshOwner.h`; the peer RPC's two went with v0.53.0)
        and the include path that serves them;
      - the members deprecated by doc comment in R4 (the facade's and the hub's network status, `WarmPeerForThread`,
        `RetryPeerDial`, the hub-only `MakeMessagingShellPorts`, `HubNetworkOwner::Host()` with
        `ConversationsHub::Mesh()`, `ThreadPeerLinkView::detail`).
      The app's include check already flags the old paths, since delivery and messaging no longer list them. Nothing
      of these is kept past that release, and none goes earlier on its own.
      Built, after the app's pins batch merged (it uses none of these): all of the above in one change. With the hub's
      forwards gone, `HubNetworkOwner` keeps only what messaging reads (the records' network, whether it runs, the
      published addresses); the network's own state (`Host`, `AddressDisclosure`, `Reachability`, `LastError`, the
      probe, UPnP, `LinkCount`, `SetOnReachabilityUpdated`) moves down to `HubMeshOwner`, which the app's mesh owner
      already derives. The hub's stop no longer clears the reachability callback: it is the app's, set on its owner.
      The records' modules include no mesh proper any more: `[records]` closed empty and is gone from
      `network_includes.txt` (two lists now, never another), and `check_module_edges.py` drops its alias check with
      the aliases.

**Size:** about 150 lines added now; about 300 removed later.
