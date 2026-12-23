# Calls through live — current state

**Updated:** 2026-12-23
**Phase:** C1 and C2 are built and read in review (PR #129): calls reach the network only through live. With them, on
the same branch: C3 but its close, and C4's deprecations, so the first release has both ways. Left after it: an app moves
(§ What an app moves), then the removal, which also closes `[calls]`.
Every release of this project is tagged only after the app's `main` has built against its candidate.

Ordering: [PHASES.md](PHASES.md). Why: [DECISIONS.md](DECISIONS.md).

## What C1 changed in the design

- **`LiveRelayCandidate` stays an alias until C2.** Nothing in live reads a candidate: calls rank them and calls'
  hop path reads them back through `ILivePolicy::RelayCandidates`. With the hop service in live (C2) the ranking is
  live's own and the candidates leave the product's port; a struct now would be converted twice for nothing.
  **CT002 is not met for this word until C2:** CT002 counts no alias. No release hands the alias to the app as live's
  word: C1 and C2 ride one tag, or the app names `LiveRelayCandidate` only from the tag where it is live's own type.
  The app names it nowhere today (checked 2026-12-23). Met in C2 by the second way: the word is gone (§ What C2
  changed).
- **The sender instance is a function, `NewLiveSenderInstance()`** (hub/LiveSenderInstance.h, no mesh include), not a
  member of `LiveFrameChannel`: the pair path asks for it, and the frame channel is the relay seat's.
- **The mesh's values convert in one place,** hub/LiveMeshValues: the quote and the gate, the punch signal, the
  network change, the pair's reach request and its link.
- **The pair path's reach takes a case and an intent** (`LivePairReach.h`): the product says why (connect, answerer
  dial, standby, re-anchor, TX-only escalation) and whom (the peer's keys, its role, the peer's relays, the answerer's
  hold); live builds the rest from the pair's path policy. The coordinator object stays the product's lend until C2,
  when the pair path owns it (§ What C2 changed). Whether a direct link was punched travels as `LivePairLink::punched`:
  `LiveLinkKind` keeps its three values, and calls' standby priority reads it.
- **The relay seat in live's words is `LiveRelaySeatRequest`,** which gained `publishers`; the port's `SeatAsk` gives
  it, the old `SeatRequest` answers only while a product gives none (gone in C2).

## What C2 changed in the design

- **Who may call takes new member names beside the old.** A member's type cannot be deprecated in place, so records'
  word arrives as `HubPolicyPrefs::live_invite_policy`, `BlockedCallInvite::policy` and
  `CallStack::SetCallInvitePolicy` (and the session manager's), beside the mesh-typed members, which are deprecated by
  doc comment and bridged (`LiveInvitePolicyOf`, `InboundAudienceOf` in CallTypes.h). Calls hold records' word inside.
  The old members and the bridges go in C4's removal; messaging's `[mesh-types]` entry for `HubPolicyPrefs.h` goes
  with them, so C3's check follows that removal.

- **Calls' 1:1 path reaches through the pair path.** `CallDirectPath` gives a case and an intent (its peer's keys,
  its role, the relays the peer advertised, the answerer's hold, a TX-only restart's insistence) and keeps the link in
  live's words (`LivePairLink`); it builds no mesh request.

- **The pair path owns its reach, not `LiveMeshNetwork`.** One coordinator per pair, inside `LivePairPath`, as
  DESIGN's table has it (C1's note and PHASES had the binding build it). Calls hand on `LivePairReachDeps` whole — the
  dial registry, the circuit reach, the lane, the seed park, the Diag probe — and call the pair path for the rest: the
  punch, the dial key, a path forgotten or released, whether a connect found no seed. A mesh rewire or stop is one
  `SetReach`. The mesh-typed ways in (`LivePairConnectRequest`, `on_link_ready`, the lent coordinator) went. The group
  path's probe of a member's device has its own reach, `LivePeerProbe`, so it never disturbs a pair's. The binding
  makes the deps (`LiveMeshNetwork::PairReach`).

- **`LiveMeshNetwork` wires the mesh, and products subscribe to it.** Calls' `CallMediaPlane` went. Beyond CT003:
  - Both hooks are set once, at the make. A product subscribes its functions (`LiveNetworkUser`: a relay chosen, a
    punch request, a network change), each of which only posts to its own owner. A punch request has one answer, so a
    second product that takes them is refused.
  - A hook runs a product's function under the users' lock, which `Unsubscribe` and `Close` take: neither returns while
    a hook is inside one. `Close` empties the slots before it takes the lock, since that waits for the mesh's lane.
  - After `Close` a direct path is allowed to nobody (it fails closed), and a punch request is answered with an error
    instead of dropped.
  - What peers said of themselves is on `LiveDevice` (above), which a reset clears, so `Close` has none to drop.
  - `CallStack` lets a lent binding go at the end of `ResetSessions` and of `Shutdown`; its owner closes it then.
  - `LiveHost::StartTransport` takes the binding. `CallStack::BindTestMediaPath` and `LocalMeshView` went: a test stands
    in for the mesh on the binding (`BindTestPath`) and for the transport on the stack (`BindTestTransport`).
- **No mesh word reaches calls through a live header.** The include check sees only direct includes, and the first
  account of C2 missed what calls still read through live's: the mesh's clock, its relay client, its dial registry and
  its hop candidates. Outside the deprecated surface (C4) calls' code now names only `MediaChannel` (CT005) and identity's
  `ContactIdKind` (its own step). Live's hub takes `LiveClock` everywhere; `MonotonicNowClock` went.
- **Two of CT003's names stay in calls, without the mesh.** `CallMeshGlue` is calls' own ports now, renamed `CallNodePorts` for what it is (what a call asks of
  this node, answered by the binding, the app and the stack) and names no mesh type; its tests and a probe outside this
  repository fill single members of it. `CallDirectPathDeps` holds the transport, live's `LivePairReachDeps` and calls'
  own policy. `LocalNetworkReaction` stays, deprecated, until C4's removal: it is the way for a stack that makes its own
  binding (CT003's amendment has the first two).

- **Live's reach signals sit behind a carrier port.** `LiveReachSignaling` holds the mesh's punch exchange and
  relay hint (behind its own `Mesh` part, so its header names no mesh type); calls' `CallReachSignals` is its
  `ILiveReachCarrier`, encoding them on calls' wire as before and handing back what it receives. The outgoing and
  burst Diag lines are live's; the incoming ones stay with the carrier, which knows the call they came for.

- **The hop service is live's.** The device's relay deps, the hop ranking, V050's planning, the hop plan and the
  relay caps moved to live's hub under live's names; `CallPlannedHop` and `CallHopReport` are aliases of live's
  `LivePlannedHop` and `LiveHopReport` (the app's store builds them). Planning no longer reads calls' sessions: it
  asks a planned-hop port, which calls bind to the session record (`PlannedHopOfSessions`). The listen-address
  helpers that read a peer id off an address went to calls' hub with their test, because they use the relay caps'
  parser. `[calls]` lost 11 entries.

- **The hop pick walks in live.** `LiveHopPick` (one per relay path) ranks the relays for an ask (the session's
  other members, a named hop, the invite's planned hop) and walks them: it registers a seed's address, reaches a hop
  by circuit, skips one not dialable or one another dial holds, and asks the product to attach to each in turn. Its
  verdict is the hop that holds, each failure, or a stale stop when the relay path moved on. Calls keep who picks
  (`DecideSoftMigrate`), the re-pick on the current hop, their words before each attach, the attach itself (still
  calls' seat notice), the record and the group's relay announce. A walk's continuations are the pick's own events;
  calls' `hop_migrate_event::Continue` went.

- **The relays left the product's port; `LiveRelayCandidate` is not built.** With the ranking live's own, a product
  had nothing to answer in `ILivePolicy::RelayCandidates` but live's ranking handed back, so the method and the alias
  went: the pick reads live's ranking, and an ask names a hop to avoid (the relay just lost) instead of the product
  filtering the list. No candidate crosses the port in either direction; inside live the ranking stays in the mesh's
  type, which is live's binding. This takes the second way the C1 condition allowed (it leaves the port) rather than
  the first (a struct); accepted in review, recorded as CT002's amendment (DECISIONS).
- **A seat is asked only in live's words.** `ILiveRelayPathHost::SeatAsk` returns a `LiveRelaySeatRequest` and is
  pure; `SeatRequest` (the mesh's attach request) and calls' `MakeRelayAttachRequest` went.
- **What peers say of themselves is the device's.** `LiveDevice` keeps each peer's latest `LivePeerCaps` (whether it
  serves as a media relay) until a reset; calls tell it what an invite, an answer or a caps update said, and read it
  for the ranking's media-relay ads (the reads move into live with the binding, `LiveMeshNetwork`).
- **An attach begins in live.** `LiveRelayPath::BeginAttach` keeps one take at a time: it says whether the take
  started, the session is on a seat already, or a take is in flight on the same relay or another; `TakeAttached` loads
  the product's key, takes the seat and ends the dial when the take fails. Calls keep what each start means for a call:
  the publisher the notice named, the subscriptions, holding a notice for another relay as the next take, the attach
  wait, their words. The attach notice itself (`CallSfuAttachDetail`) stays calls' wire.

## What an app moves (C4)

Each old member works until the removal, and names its replacement in its doc comment. In any order, in one change:

1. **`CallStackDeps::network`** in place of `mesh`, `mesh_config`, `list_directory_nodes`, `node_reputation`,
   `list_dht_nodes`, `effective_seeds`, `seed_dial_ok`, `connectivity`, `media_relay`, `set_on_relay_chosen` and
   `address_disclosure`: the same values, as `LiveMeshNetwork::Deps` (`mesh` is `host` there), in one
   `LiveMeshNetwork::Make`. `set_on_relay_chosen` is required: an owner with no use of the slot passes
   `LiveMeshNetwork::RelayChosenSlotOf`. Make it once per profile, before the first `BuildSessions` (a repeated
   `BuildSessions` keeps its sessions and its binding, and a second make is refused while the first is open); `Close` it
   after `ResetSessions`, or after `Shutdown`, and before the mesh's objects go.
2. **`LiveMeshNetwork::OnLocalNetworkChanged`** in place of `ReactCallsToNetworkChange`, right after the app's own
   `MeshHost::OnLocalNetworkChanged`, with the same change (null when the mesh made nothing of it). With 1, or not at
   all: a lent binding tells the calls itself, so making both calls would count each change twice. The old call reached
   the stack at any time; the binding tells only a stack that has its sessions. Start to watch the network after
   `BuildSessions` and stop before `ResetSessions`, or the first state a watch reports is lost.
3. **`SetCallInvitePolicy`**, `BlockedCallInvite::policy` and `HubPolicyPrefs::live_invite_policy` in place of
   `SetInboundCallAudience`, `audience` and `live_session_invite_policy`; the stored names read and written with
   `LiveInvitePolicyFromName` and `LiveInvitePolicyName` are the same ones.
4. **`CallDevice::NodePorts`** in place of `MeshGlue` (a probe that filters what it registers).

## Settled in review

- The mesh side read by its owner: no mesh change; all five of step 3's inherited choices can be kept; a relay serving
  hops decodes the frame header, so the frame stays out of comms.
- One `LiveMeshNetwork` per connectivity in every build; its teardown and order; the network change's order and
  threads (DESIGN § Where the mesh is wired; CT003).
- "Who can call me" is one records word (CT006); the clock is live's own interface (CT002).

## Open

1. **Signatures** of live's words: C1's. No word is an alias now (`LiveRelayCandidate` left the port in C2).
2. **The media frame's home** after step 3: the mesh proper or its vocabulary repository (step 3's choice).
3. **Pricing.** The known point where a pricing need comes first is a relay quote's price: a paid media relay
   (pp-specs' bank program). If pricing needs the price in its own words, or opaque, `LiveRelayQuote` follows it, and
   that work goes before C1.
4. **Calls' tests script the mesh's reach.** Their fakes implement `mesh::IDialRegistry` and `mesh::ICircuitHopReach`,
   seen through live's headers, so the include check does not list them. Step 3 inherits it: when the interfaces' home or
   shape changes, these fakes follow.
