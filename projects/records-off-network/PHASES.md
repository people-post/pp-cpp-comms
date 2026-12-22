# Records off the network — phases

Ordering only; status lives in [CURRENT_STATE.md](CURRENT_STATE.md). Design: [DESIGN.md](DESIGN.md). One project,
one branch, a commit per step; draft until done. No wire change in any phase; each runs the full ctest and the lab.

## R0 — The design reviewed

- [ ] The design and RO001–RO006 reviewed; the open points settled.

## R1 — The ports, additive

- [ ] `Lane` and each port's lane; the lane-to-class map with its build check, and a test pinning today's classes.
- [ ] `IAccountCardExchange`, `IRelayWatch`, `PeerReach`, `Audience`, `PeerLinkPhase`, `TransferWait`, with fakes in
      the modules' testing kits.
- [ ] The existing transports implement the new ports; the records' users move to them. Nothing moves yet.

**Size:** about 350 new lines and 200 of fakes; about 300 changed where records call the transports today.

## R2 — `net_binding`, and the moves

- [ ] The module, its build target and its place in `cmake/PpComms.cmake`.
- [ ] The Amp transports, `PeerPort`, `PeerRpc`, `PeerAccess`, `MessagingShellPorts` and `HubMeshOwner` move; the
      `RecordsNetwork` bundle; `AttachToMesh` / `DetachFromMesh` take it; `NodeRelayAccess` and the orchestrator take
      their transports from it.
- [ ] The 11 real-network test files move with them, in the default run; `traffic_classes_test` splits.
- [ ] Forwarding headers at the old paths for what the app includes (`PeerPort.h`, `PeerRpc.h`, `HubMeshOwner.h`),
      deprecated by their doc comments.

**Size:** about 3,300 lines of code and 3,000 of tests moved; about 250 new or changed (the bundle, the hubs' wiring).

## R3 — The check

- [ ] `check_module_edges.py`: `amp/` and mesh proper only in `net_binding` and `live`; calls' files on a list that
      only shrinks; `mesh/types/` outside those on a second list that only shrinks.

**Size:** about 60 lines (the check and its two lists).

## R4 — The app's surface

- [ ] The facade's network status (reachability, probe, UPnP, link count, last error, relay load) and its mesh types
      (`ReachabilitySnapshot`, `MeshPeerLinkPhase`, the audiences) deprecated by doc comments, with the records' words
      beside them (RO004, RO005).
- [ ] The app told what to read instead and which include paths changed; the release and its pin order lined up.
- [ ] After the app has moved: the deprecated members and the forwarding headers removed (a later release).

**Size:** about 150 lines added now; about 300 removed later.
