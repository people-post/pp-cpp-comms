# Calls through live — decisions

Prefix **CT**. Accepted 2026-12-23 (structure decisions under the dependency graph; the text settled in review), from
the dependency graph (pp-specs `programs/dependency-graph`, step 2). Context: [DESIGN](DESIGN.md).

---

## CT001 — Path choice is the live session's; calls ask live for it

**Date:** 2026-12-23
**Status:** Accepted 2026-12-23: from the dependency graph (the direction Hongwei's), text settled in review

**Decision:** calls include neither Amp nor mesh proper. Choosing a path to a call's peer (every reach request: connect,
standby, re-anchor, TX-only escalation, upgrade), choosing and attaching a hop for a group call (ranking, planning and
its quote probes, the pick, re-attach), and keeping who advertised a media relay move into `live`. Calls keep who is in
a call, its signalling and codec, its key, its billing, and when a path opens and closes in call terms.

**Rationale:** a call is stated in records', the live session's and media's words, not in reach's (DG002). The hop
service in live serves any product on live, not calls alone.
**Alternatives:** calls keep hop planning and the reach requests, retyped in live's words (the words move but the job
does not: calls would still decide paths, and the next product on live would plan hops again).

---

## CT002 — Live's surface toward calls names no Amp or mesh type

**Date:** 2026-12-23
**Status:** Accepted 2026-12-23: from the dependency graph (the direction Hongwei's), text settled in review

**Decision:** where live's headers that calls use now pass a mesh or Amp type through (`PeerReachCoordinator`,
`PeerReachRequest`, `PeerLinkKind`, `MediaRelayAttachRequest`, `MediaRelayAttachPorts`, `MeshHopCandidate`,
`MediaRelayQuote`, `MediaRelayClientHealth`, `adp::Clock`), they take live's own types: `LiveLinkKind` and
`LiveRelayHealth` (exist), `LiveRelayCandidate`, `LiveRelayQuote`, `LivePeerCaps`, `LivePunchSignal`, `LiveRelayHint`,
`LiveNetworkChange` and `LiveClock` (new). An alias of a mesh or Amp type does not count as live's word, with no
exception: `LiveClock` is live's own one-call interface, adapted to Amp's clock inside live.

**Amended 2026-12-23 (C2, settled in review):** `LiveRelayCandidate` is not built. With the hop ranking live's own,
the relays left the product's port (`ILivePolicy::RelayCandidates` went): live's pick reads live's ranking, and a
product's ask names hops by peer id (`LiveHopAsk`: the named, planned and avoided hop). A product that must narrow the
relays later gets a policy answer in live's words then.

**Rationale:** the include check sees only direct includes; a calls file that names `mesh::` through a live header is
still stated in reach's words. Live's own types are also the surface step 3 keeps when the mesh's half moves under it.
**Alternatives:** stop at the include check (the list closes, the dependency stays).

---

## CT003 — Live wires the mesh, in one binding object

**Date:** 2026-12-23
**Status:** Accepted 2026-12-23: from the dependency graph (the direction Hongwei's), text settled in review

**Decision:** a composition header in live, `LiveMeshNetwork`, takes the mesh objects the app holds (host, connectivity,
media relay, the disclosure gate, seeds and directory rows), builds what the pair and relay paths run on, sets the
connectivity's signalling-punch hook and subscribes to relay-chosen through the function the connectivity's owner gives
(that slot stays the owner's), and answers live's questions of the network (may a direct path to this peer be used, our
addresses to advertise). There is exactly one per `MeshConnectivity`, shared by every product on live, since each hook
holds one function: its make fails in every build when another holds that connectivity. In `Close()`, after every
product on live has stopped and before the mesh objects go, it empties the punch hook and unsubscribes its relay-chosen
function through the owner's function. The app tells it of a network change after its own
`MeshHost::OnLocalNetworkChanged` call, with the same change. No callback changes thread: the hooks arrive on the
connectivity's owner or Amp's IO and are posted to each user's owner, as calls post them to their loop today; the
questions are answered on the asking owner from the any-thread snapshots read today (the disclosure gate's, the
connectivity's local view); the network change is posted to each user's owner, never run inline. `CallStackDeps` takes
it in place of the mesh pointers; `CallMediaPlane`, `CallMeshGlue`, the paths' deps headers and `LocalNetworkReaction`
leave calls.

**Amended 2026-12-23 (C2, settled in review):** `CallMeshGlue` and `CallDirectPathDeps` stay in calls as calls' own
ports, and name no mesh type. A punch request has one answer, so a second product that takes them is refused: for now
the first product to take punch requests has them all. When a second one needs them, a request goes to the user that has
a session with that target, not to whoever subscribed first (a direction, not built).

**Rationale:** wiring the mesh is no call's job. One object, built by whoever owns the mesh, serves every product on
live, and is the one place step 3 rewires.
**Alternatives:** the wiring in `net_binding` (records' binding; live is the realtime binding already); the app wiring
live directly from its mesh owner (more of the mesh on the app's side of comms' surface).

---

## CT004 — Calls carry live's reach signals; the bytes do not change

**Date:** 2026-12-23
**Status:** Accepted 2026-12-23: from the dependency graph (the direction Hongwei's), text settled in review

**Decision:** live owns the signalled punch exchange (H012) and the relay hint (H011). It hands calls a
`LivePunchSignal` or a `LiveRelayHint` to send to the call's pair peer through a carrier port calls implement, and
takes the ones calls receive. Calls' control codec encodes them as today, field for field.

**Rationale:** the signals are the live session's (DG003, 3); the signalling that carries them is the call's. The
carrier port keeps the call-control wire as it is.
**Alternatives:** live encoding the signal and calls carrying opaque bytes (the codec's JSON fields would move into live
for the same wire; possible later, not needed now).

---

## CT005 — The media channel byte is a ground value; the media frame stays behind live

**Date:** 2026-12-23
**Status:** Accepted 2026-12-23: from the dependency graph (the direction Hongwei's), text settled in review

**Decision:** `mesh/types/MediaChannel.h` is one word for media, live and a relay, and a plain value in the vocabulary
repository DG003 counts as the ground. Media keeps its include; the module check allows that header by name to media,
live and calls, off the `[mesh-types]` list. Calls stop seeing the media frame (`mesh/l4/shared/MediaFrame.h`): its
one use moves to live's frame channel and its tests use live's kit. Where the frame lives is step 3's choice.

**Rationale:** a copy in media would spell one word twice (DG004, 2). The frame is mesh proper and depends on Amp's
traffic class, so it is not ground today; a relay serving hops reads it, so it cannot move with the live session alone.
**Alternatives:** a media-own channel type converted at live's line (two spellings, a conversion on every packet).

---

## CT006 — Who may call is records' word, taken by calls and messaging alike

**Date:** 2026-12-23
**Status:** Accepted 2026-12-23: from the dependency graph (the direction Hongwei's), text settled in review

**Decision:** the stored preference "who can call me" is `LiveInvitePolicy` (Everyone, Contacts, Nobody) in
`conversation/types`, beside `GroupInvitePolicy`, in place of the mesh's `InboundAudience`. Messaging's
`HubPolicyPrefs::live_session_invite_policy` and calls' `SetInboundCallAudience`, `CallSessionManager` and
`BlockedCallInvite` all take it, in the same phase. Its name functions write and read today's stored names
(`everyone`, `contacts_only`, `nobody`, unknown names reading as the given fallback), pinned by a test.

**Rationale:** whether a person may call is a rule about people; the network has no part in it. One preference is one
word: a calls-own type beside records' would make the app convert between two enums for one setting. Calls sit above
conversation, so both can take it from there.
**Alternatives:** a calls-own `CallAudience` (the app converts; records keep the mesh's word); records' `Audience` with
a Nobody added (two meanings on one word: it says who learns our address).

---

## CT007 — The tests move with what they test; `[calls]` closes

**Date:** 2026-12-23
**Status:** Accepted 2026-12-23: from the dependency graph (the direction Hongwei's), text settled in review

**Decision:** tests of the code that moves into live move with it; calls' tests that used a fake relay client, sealed
frames, a manual Amp clock or real mesh objects use live's test kit (`SimRelay`, `SimPair`, `LiveSim`, live's manual
clock) and `LiveMeshNetwork`. `live_timing_pins_test` moves to live. All stay in the default run. When the last entry
goes, `[calls]` and its section are removed.

**Rationale:** as RO006: a test lives with the code it tests, and nothing leaves the default run.
**Alternatives:** keep calls' mesh-backed tests on a test-only list (a list that never empties).
