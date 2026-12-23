# Calls through live — design

## The rule

A unit depends on another only when its job is stated in the other's words (pp-specs DG001). A call is stated in
records' words (who is in it, its signalling), the live session's (its frames, its paths) and media's (its devices and
codecs). It is not stated in reach's: which address to dial, which relay to attach, how to punch. Those are the live
session's job, and the live session sits on reach (DG002).

**Requirement (step 2):** no calls file includes `amp/` or mesh proper (`mesh/` outside `mesh/types/`). What calls
asks of the network it asks of `live`, and the part of live's surface that calls uses names no Amp or mesh type, so
calls is not stated in reach's words through live either. `[calls]` in `scripts/check/network_includes.txt` closes
empty. Neither the wire nor stored data changes.

`live` is a binding module already (step 1): it may include Amp and the mesh, and it does, in 23 non-test files. So the
work is of two kinds: code that does path choice moves from calls into live, and live's surface toward calls takes
live's own words where it now passes the mesh's types through.

## Inventory (measured at v0.58.0)

`[calls]` holds 37 entries in 24 files, 15 of them not tests; `[mesh-types]` holds 15 calls entries. The calls
modules' non-test files, by what they use the network for. Classes: **(i)** wiring the mesh: it leaves calls for
live's network binding; **(ii)** path choice: it moves into live; **(iii)** calls logic that keeps its job and takes
live's word; **(iv)** the app's surface; **(v)** a value calls shares with live and media; **(vi)** dead: the include
is unused.

| File | Uses (from) | Class |
|------|-------------|-------|
| hub/CallMediaPlane.* | `MeshConnectivity`, `MeshHost`, `MeshMediaRelay`, `PeerReachSelect`, `MeshHopTypes`: fills the direct and relay deps from the shared mesh objects, starts live's transport | i |
| hub/CallStack.* | `MeshHost` (handle, abort at stop), `Reachability`/`AmpObservedAddrs` (rank and filter our listen addresses), `AddressDisclosure` (relay-only when the peer may not learn our address; who may call); binds the connectivity's hooks (`SetOnRelayChosen`, `SetSignalingPunch`) | i, iii, iv |
| hub/CallMeshGlue.h | `AddressDisclosureGate` among closures over the mesh (listen addresses, caps, parked relays, circuits) | i |
| hub/LocalNetworkReaction.* | `LocalNetworkChange`, `DecideLocalNetworkReaction`: maps the mesh's change to `CallStack::OnLocalNetwork` | i, iv |
| hub/CallHopRelayDeps.h | `IMediaRelayClient`, `MediaRelayAttachPorts`, `IDialRegistry`, `ICircuitHopReach`, `MeshSeed`, `MeshDirectoryNode`, `ServiceLoad` | i |
| hub/CallDirectPathDeps.h | `PeerReachPorts`, `IDialRegistry`, `ICircuitHopReach` | i |
| hub/CallDirectPath.* | owns a `PeerReachCoordinator` and lends it to live's `LivePairPath`; builds every `PeerReachRequest` (connect, standby, re-anchor, TX-only escalation, upgrade); `PeerLinkKind`; `adp::Clock`; `NewMediaSenderInstance`; `MediaChannel` (classify packets) | ii, iii, v |
| hub/CallHopPath.* | implements live's `ILiveRelayPathHost` by returning a `MediaRelayAttachRequest`; picks a hop (register it, reach it by circuit, read the relay client's health); `MeshHopCandidate`, `MeshHopDial`; `adp::Clock`; `MediaChannel` | ii, iii, v |
| hub/CallHopPlanning.* | quote probes of the planned hop (`QuoteMediaRelayAsync`), the private-hop rule | ii |
| hub/CallHopRanking.* | `MeshHopCandidate`, `MeshSeed`, `MeshDirectoryNode`, `ServiceLoadRefusesNew` (no include of its own) | ii |
| CallHopPlan.*, PeerCapsLogic.* | `MeshHopCandidate`, `MeshHopAffinity`, `MeshHopDial` predicates, `MeshDirectoryNode`: hop scope, selection, media-relay ads | ii |
| hub/CallDevice.* | `PeerMediaRelayCaps` (who advertised a media relay), `AllowsDirect(gate, peer)` (may answer a punch), a probe `PeerReachCoordinator` (group probes) | ii |
| hub/CallReachSignals.* | owns `SignalingPunchExchange` (H012) and `CircuitR1Hint` (H011); call-control carries their signals | ii, iii |
| CallTypes.h, hub/CallSessionManager.* | `InboundAudience`: who may call me, and why an invite was dropped; the app passes messaging's stored preference (`HubPolicyPrefs::live_session_invite_policy`, the same type) | iii, iv |
| hub/CallFunctionalPorts.h | `ContactIdKind` (identity's vocabulary, through pp-cpp-core) | iv; stays (§ Vocabulary) |
| hub/CallHopRelayDeps.h `amp/link/Types.h`; `MediaRelayTypes.h` there; hub/CallSessionEvents.h `PeerReachCoordinator.h` | nothing | vi |

media: `MediaEngine.cpp`, `VideoLevelProfile.h` and its test kit include `mesh/types/MediaChannel.h`, nothing else
from the network (v).

**Tests.** Nine calls test files are on `[calls]`: three use `adp::VirtualClock`; `call_group_bed.h` and
`call_group_stack_compose_test` a fake `IMediaRelayClient`; `call_hop_path_test` and `call_live_sim_fixtures.h` seal
and open `MediaDataFrame`s and attach simulated members; `live_timing_pins_test` pins calls' timings to the mesh's
`LivePathLogic`; `testing/ConfiguredSeeds.h` and `call_stack_compose_support.h` compose a `CallStack` on real mesh
objects. Live's test kit has the same pieces in live's hands (`testing/SimRelay`, `SimPair`, `LiveSim`).

## Live's words

What calls asks for, as live names it. Several exist and pass a mesh type through; those take a live type of their own.
Signatures are settled in phase C1; the shapes below are what the review is asked to agree.

| Need | Live's word (new, or what changes) | Replaces in calls' view |
|------|-----------------------------------|-------------------------|
| A path to the call's one peer | `LivePairPath` owns its reach. Calls opens it with the peer and the call's intent; live builds the reach request for each case (connect, standby, re-anchor, TX-only escalation, upgrade) | `LivePairPathSpec{transport, mesh::PeerReachCoordinator*}`, `LivePairConnectRequest{mesh::PeerReachRequest}`, `CallDirectPathDeps::Reach()` |
| What kind of link the pair is on | `LiveLinkKind` (exists) in every pair event | `mesh::PeerLinkKind` |
| May a direct path to this peer be used | live reads the address-disclosure gate from its network binding and applies relay-only itself | `CallStack::PathPolicyFor`'s disclosure half; `AllowsDirect(gate, peer)` in CallDevice |
| A hop for a group call | live's hop service: ranking, planning, the invite's planned hop and its quote probes, SoftMigrate pick, attach and re-attach. Calls asks "a hop for this call" and gets the plan to put in its invite | `CallHopService` with `CallHopRanking`/`CallHopPlanning`, `CallHopPlan`, `PeerCapsLogic`; `ILiveRelayPathHost::SeatRequest -> mesh::MediaRelayAttachRequest` |
| A relay candidate, a relay's quote | `LiveRelayCandidate`, `LiveRelayQuote`: live's own value types | today aliases of `mesh::MeshHopCandidate` and `mesh::MediaRelayQuote` in `ILivePolicy.h` |
| A relay's health | `LiveRelayHealth` (exists) | `mesh::MediaRelayClientHealth` |
| Who advertised a media relay | `LiveDevice::NotePeerCaps(peer, LivePeerCaps)`: calls tells live what an invite, an accept or a caps update said | `mesh::PeerMediaRelayCaps` in CallDevice |
| Reach signals over the call's signalling | live owns the punch exchange and the relay hint; it hands calls `LivePunchSignal` / `LiveRelayHint` to send to the pair peer through a carrier port calls implements, and takes the ones calls receives. Calls' codec encodes them as today | `mesh::SignalingPunchExchange`, `mesh::CircuitR1Hint`, `mesh::PunchSignal` in CallReachSignals |
| Our addresses to put in an invite | live's network binding gives them filtered and ranked | `IsUsableAdpListen`, `RankAmpDialMultiaddrs` in CallStack |
| A sender instance when audio numbering restarts | live's frame channel (`LiveFrameChannel`) | `mesh::NewMediaSenderInstance` |
| A clock | `LiveClock`: live's own one-call interface (`NowMs`); inside live one adapter hands it to the mesh where the mesh takes Amp's clock; live's manual clock for tests | `pp::adp::Clock`, `VirtualClock` |
| The network changed | `LiveNetworkChange{attachment, changed, moved}`, from live's binding (§ Where the mesh is wired) | `mesh::LocalNetworkChange` in LocalNetworkReaction |

**What calls keeps:** who is in a call and the group's membership; the signalling (invite, accept, bye, glare, the
caps and mobility class each side sends) and its codec; the call's key; the pair's mobility policy
(`DecideCallPathPolicy`, K013, already in live's words); billing; when a path opens, migrates and closes in call terms;
what the app's screen reads. The planned hop travels in calls' invite as today: live chooses it, calls carries it.

**The quote and its price.** A relay's quote carries a price (`pricing_mode`, `rate`, `ceiling_bytes`,
`ceiling_amount`). Today nothing in live or calls reads it except the quote gate: calls' `CallLivePolicy::QuoteGate`
hands `rate` to pricing's `CheckRelayQuotePayable`. Ranking, planning, the probe's pick and the attach read the quote's
outcome, bandwidths and video levels, never its price. So live carries the price and does not read it; pricing can
change its form later without touching live's logic. The gate (`ILivePolicy::QuoteGate`) is the product's policy and
stays a port; `LiveRelayQuote` holds the same fields as today. If pricing needs the price in its own words, or opaque,
that need comes first and this type follows it.

## Where the mesh is wired: live's network binding

Today calls wires the mesh: `CallStack` takes `MeshHost`, `MeshConnectivity`, `MeshMediaRelay`, the disclosure gate and
the seed and directory lists in `CallStackDeps`, and `CallMediaPlane` turns them into the paths' deps. After step 2,
**live** wires them. A composition header in live, `LiveMeshNetwork`, takes the same mesh objects, builds the direct and
relay deps that `CallMediaPlane` builds today, takes over the two hooks `CallStack` uses (it sets the connectivity's
`SetSignalingPunch`; it subscribes to relay-chosen through the function its owner gives), and answers the questions in
the table above (disclosure, our addresses, network changes). `CallStackDeps` takes it in place of the mesh pointers.
`LiveHost::StartTransport(MeshHost&, MeshConnectivity&)` already lives there; it becomes the network binding's.

**One per mesh, in every build.** The connectivity's two hooks each hold one function, and a second set replaces the
first without a word: a call whose punch or relay hint stops, silently. So there is exactly one `LiveMeshNetwork` per
`MeshConnectivity`, built by whoever owns the mesh (the app, or the lab node) and shared by calls and every other
product on live, never one each. Its make fails, in every build, when another `LiveMeshNetwork` holds that connectivity
(live keeps the set of bound connectivities); a second product asks the first object for its share. If the mesh's
owner prefers the connectivity itself to refuse a second set, that is a mesh change, taken later, and the make's
refusal stays until then. The relay-chosen hook is the app's slot today (the app keeps it to remember the relay, K015,
and hands calls a `set_on_relay_chosen` function). `LiveMeshNetwork` requires that function: its make fails without
it, and it never sets the relay-chosen slot itself, so it cannot replace the app's. Whoever owns the connectivity (the
lab node too) hands in how to subscribe.

**What it holds, and per profile.** The connectivity and the media relay live as long as their owner; the host does
not (the app builds a new one at each mesh start). So `LiveMeshNetwork` takes the host as a getter, as `CallStackDeps`
does today, and never keeps a host pointer. The app makes the binding per profile, with its sessions, and closes it
after resetting them. `Close()` drops everything the binding learned (peers' media-relay caps, the punch exchange's and
the relay hint's pending state), so a new make for the next profile starts clean; a product stack still holding a
closed binding gets an error from each call, never a crash. Tests: a make, close and remake on one connectivity; a
call on a closed binding refused.

**Teardown.** `LiveMeshNetwork` hooks into a connectivity it does not own, with closures into itself: it sets the
connectivity's signalling-punch slot, and subscribes its relay-chosen function through the function its owner gave
(the slot itself stays the owner's). It undoes both itself, in `Close()` (and in its destructor if `Close` was not
called), on the connectivity's owner, as `CallStack::ReleaseOnOwner` does today: the punch slot set back to empty, its
relay-chosen function unsubscribed through the owner's function. The order at shutdown is fixed:

1. every product on live stops (calls: `CallStack::Shutdown`), so nothing asks the binding any more;
2. `LiveMeshNetwork::Close()`: the punch slot emptied, its relay-chosen function unsubscribed, its deps dropped, its
   connectivity freed for a later make;
3. the mesh objects stop and go.

The hooks' closures hold a token of the binding's life, not the binding: a hook already running when `Close` starts
finds the token spent and drops its event, as today's closures hold the calls loop's reference and not the stack. The
app owns the order; the binding refuses use after `Close` instead of reaching a freed mesh. A test builds the binding
on the mesh's harness connectivity, closes and destroys it, fires both hooks, and checks nothing of live's is called,
a relay chosen still reaches the owner's own function, and a new make succeeds; it runs in the sanitizer job.

**The network change.** The mesh has no event for it: `MeshHost::OnLocalNetworkChanged` is an input the app calls.
The app keeps that call, which is the mesh's, and calls `LiveMeshNetwork::OnLocalNetworkChanged` beside it with the
same change. It replaces the app's `ReactCallsToNetworkChange`. Routing the mesh's own input through live would make
live the way in for a change the whole mesh (records' binding too) depends on; a mesh observer hook would add a second
way in for one caller.

- **Order:** the mesh's call first, then live's, with the same change, as the app does today (the mesh reacts, then
  each participant).
- **What live reads while it reacts:** the change itself (whether the attachment changed) and the mesh's own decision
  on it (`DecideLocalNetworkReaction`'s `probe_links`, which becomes `moved`); then, on each user's owner, a moved
  network makes the pair path and the hop re-dial, which reads the mesh's dial registry, listen view and reach record
  as the mesh's call has just left them. Called in the other order, those re-dials would run on the old view.
- **No mesh decision:** when the app has no mesh change to give (the mesh not running), `LiveNetworkChange` carries
  the new attachment with `changed` and `moved` false, as today's null pointer does.
- **Only the mesh's call made:** live's users do not hear of the change. Their paths recover by their own liveness
  (silence, failover, path lost) and their mobility class stays stale until the next change: slower, never wrong in
  state. The binding's doc comment says the two calls go together.
- **Test:** at the binding, on the mesh's harness, the change in the app's order reaches each user once, on its owner,
  with `moved` as the mesh decides it.

`CallMediaPlane`, `CallMeshGlue`, `CallHopRelayDeps.h`, `CallDirectPathDeps.h` and `LocalNetworkReaction` leave calls.

## The check

- `[calls]` closes empty and its section goes, as `[records]` did: the header then says no module but the binding
  modules may include Amp or the mesh.
- `[mesh-types]`'s calls entries go with the code that has them, except identity's vocabulary arriving through
  pp-cpp-core (`ContactIdKind`), which waits for the identity step as records' does (RO003).
- `mesh/types/MediaChannel.h` stops being on a list (CT005): the checker allows that one header to media, live and
  calls by name.

## Vocabulary

**The media channel byte** (`mesh/types/MediaChannel.h`: the kind in the high nibble, the video level or data channel
number in the low one; pp-specs contracts/media MEDIA_CHANNELS) is one word: media labels its packets with it, live
carries them, a relay reads it for its class. It is a plain value with no behaviour in the vocabulary repository all
three pin, which DG003 counts as the ground. So it stays where it is and media keeps its one include; a copy in media
would give one word two spellings (DG004, 2).

**The media frame** (`mesh/l4/shared/MediaFrame.h`) is one word as well: the same sealed bytes on a direct path and
through a relay, read by both ends and by the relay. Unlike the channel byte it lives in mesh proper and depends on
Amp's traffic class. In step 2 calls stops seeing it (its one use moves to live's frame channel, its tests use live's
kit); where it lives is step 3's choice (§ Step 3).

**Who may call: one word for one preference.** The stored preference "who can call me" (`call_invite_policy`:
`everyone`, `contacts_only`, `nobody`) is read by messaging (`HubPolicyPrefs::live_session_invite_policy`) and applied
by calls to an invite; today both hold the mesh's `InboundAudience`. It is a rule about people, so it is records' word:
`LiveInvitePolicy` (Everyone, Contacts, Nobody) in `conversation/types`, beside `GroupInvitePolicy`, with its name
functions writing and reading the stored names as today. Calls and messaging both take it in C2, so the app passes the
one value it reads; messaging's `[mesh-types]` entry for it goes with it. A test pins each value's stored name both
ways and the fallback for an unknown name.

**Identity's vocabulary** (`ContactIdKind` through core) stays, as for records, until the identity step.

## The app's surface

What the app sees change (calls' `[composition]` and `[app]`, live's `[composition]`):

| Today | After |
|-------|-------|
| `CallStackDeps` with `mesh::MeshHost*()`, `MeshConnectivity*`, `MeshMediaRelay*`, `AddressDisclosureGate*`, `MeshSeed`s, `MeshDirectoryNode`s | `CallStackDeps` with a `LiveMeshNetwork` the app builds from the same objects |
| `CallStack::SetInboundCallAudience(mesh::InboundAudience)`, `CallSessionManager::SetInboundCallAudience`, `BlockedCallInvite::audience`; messaging's `HubPolicyPrefs::live_session_invite_policy`; the app's `InboundAudienceFromName` and `InboundAudienceName` (reading the preference, naming a blocked invite's setting) | records' `LiveInvitePolicy` in each, and its `LiveInvitePolicyFromName` and `LiveInvitePolicyName`, under the same stored names |
| `ReactCallsToNetworkChange(NetworkChange, const mesh::LocalNetworkChange*, CallStack&)` | `LiveMeshNetwork::OnLocalNetworkChanged`, beside the app's own `MeshHost` call |
| `CallStack::BindTestMediaPath(…, IDialRegistry*, ICircuitHopReach*, IMediaRelayClient*)`, `LocalMeshView()` | on `LiveMeshNetwork`, or gone where nothing outside calls reads them |
| calls/testing `ConfiguredSeeds.h`, `call_stack_compose_support.h` (mesh types) | live/testing |

As in step 1: the old members are deprecated by doc comment, each naming what to call instead, in one release; the
app moves its pin and its calls; a later release removes them (PHASES C4). The app's own Amp and mesh includes are its
own business; this project changes only what comms' headers bring.

## Step 3

Step 3 moves the mesh's live half (`live`, `media_plane`, and the three call-only reach pieces) into comms' `live`
(DG003, 3; DG005, 3). These choices in step 2 are ones step 3 builds on:

1. **Live's surface toward calls** (the table above) is the unit's surface after step 3 too. Step 3 changes what is
   under it, not what calls sees. A shape step 3 cannot keep should be named in this review.
2. **The three call-only reach pieces run in comms' live from step 2**: live owns the `SignalingPunchExchange` and
   `CircuitR1Hint` instances and a peer's media-relay caps, sets the punch hook and subscribes to relay-chosen through
   its owner. Their code stays in the mesh until step 3 moves it; then only include paths change in live.
3. **`LiveMeshNetwork` is the seam.** After step 3 it binds comms' live to the mesh's reach and connectivity only; the
   mesh's `live` and `media_plane` it wraps today come inside.
4. **The media frame's home.** A relay serving hops (the mesh's media relay, run by a node) decodes a frame's header,
   so the frame cannot move into comms with the live session. It stays a shared value in the mesh or in its vocabulary
   repository; step 3 decides which.
5. **The clock.** `LiveClock` is live's own interface, adapted to Amp's clock in one place inside live. If the ground
   gains a clock, `LiveClock` can become it; step 3 needs nothing from it.

## Wire

Unchanged: the call-control messages and their codec, the punch and relay-hint signals, the planned hop in an invite,
the live path messages, the media frames, every timeout. Code moves between modules, and types change names at the
calls–live line only. The lab's call scenarios run at every phase.

## Out of scope

- **Step 3**, the live session as one unit across repositories (above).
- **The identity step**: `ContactIdKind` and the directory's words.
- **Broadcast** and other products on live: they gain live's hop service and network binding; moving them onto it is
  their own change.
