# Records off the network — current state

**Updated:** 2026-12-22
**Phase:** R1 built (draft PR); R2, the module and the moves, next.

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

## What R1 changed in the design

- The port is `IPeerReach`: `PeerReach` is already delivery's enum (Full / ExistingLinkOnly), on about 20 lines.
- `PeerLinkPhase` lives in delivery/types, since delivery's port returns it.
- `NoteDirectChat` takes a peer key, not only an account: a copy exchanged over a device's link marks that device,
  and a device not on the account's card yet is not among the account's devices.
- `IRelayTransport` and `IStoreChannelOpener` are core's: their lanes are named constants in delivery's `Lane.h`.

## Open for R4

- The mesh's `DirectAudience` has four values (Friendly and Nobody too), and the live session's invite setting is an
  `InboundAudience` with Nobody: `Audience { Everyone, Contacts }` covers what records read (whether a stranger may
  have our key card), not the settings themselves. R4 decides whether `Audience` grows or the settings stay the
  network's.
- The chat's link view shows a retry on Backoff and "via a hop" for a carried link; `PeerLinkPhase` has neither. The
  view keeps the mesh's snapshot until R4 decides what the chat shows of them.
