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

- [ ] `check_module_edges.py`: `amp/` and mesh proper only in `net_binding` and `live`; calls' files on a list that
      only shrinks; `mesh/types/` outside those on a second list that only shrinks; a third list that only shrinks for
      the hub's files that still include mesh proper (`messaging/hub`: `MeshHost.h`, `Reachability.h`,
      `PeerReachSelect.h`, the circuit and media relay types, about 20 include lines), each entry naming the R4 item
      that removes it. The check lands now and guards what R2 won; R4 empties the third list.

**Size:** about 80 lines (the check and its three lists).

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

- [ ] The facade's network status (reachability, probe, UPnP, link count, last error, relay load), its warm and retry
      dial calls, and its mesh types (`ReachabilitySnapshot`, `MeshPeerLinkPhase`, the audiences) deprecated by doc
      comments, with the records' words beside them (RO004, RO005: an opened chat, the link phase, the audience).
- [ ] The facade's `SetOnReachabilityUpdated` deprecated, its comment pointing to the mesh owner's own
      `HubMeshOwner::SetOnReachabilityUpdated` (in `net_binding`), which the app's mesh owner fires itself; the hub
      only forwarded it. `SetOnLinkStateChanged` stays: the status line's state (`LinkStatus::State`) is already
      delivery's word, and a peer's link is `PeerLinkPhase` (RO005).
- [ ] The app told what to read instead and which include paths changed (`PeerPort.h`, `PeerRpc.h` from
      `net_binding`, listed in its `interface.txt`); the release and its pin order lined up.
- [ ] After the app has moved: the deprecated members and the forwarding headers removed (a later release).
      **Removal point of the five forwarding headers** (`net_binding/compat/`: `delivery/PeerPort.h`,
      `delivery/PeerRpc.h`, `delivery/AmpDirectChatTransport.h`, `messaging/hub/MessagingShellPorts.h`,
      `messaging/hub/HubMeshOwner.h`): the app moves all five includes at its pin of R2's release (its include check
      flags the old paths once delivery and messaging stop listing them), so any release after that pin has merged
      drops them, at the latest R4's removal release. They are not kept past it.

**Size:** about 150 lines added now; about 300 removed later.
