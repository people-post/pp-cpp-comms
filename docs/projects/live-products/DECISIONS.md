# Live products — decisions

Prefix **LP**. LP001–LP005 proposed and accepted 2026-12-11 (Hongwei, with DESIGN's five open questions on their defaults), from Hongwei's direction of the same day: the parts of calls'
orchestration that any live product needs move down into `live`, behind an interface a product outside this
repository can use, and calls moves onto them. The Status lines of the decisions they amend change in the PR that
accepts them ([DESIGN § Status lines](DESIGN.md#status-lines-that-change-on-acceptance)).

---

## LP001 — A product outside this repo composes the engine

**Date:** 2026-12-11  
**Status:** Accepted (Hongwei, 2026-12-11). Builds on [LS001](../live-sessions/DECISIONS.md#ls001--one-live-session-engine-in-live-by-composition-policy-stays-per-product),
[LS006](../live-sessions/DECISIONS.md#ls006--lives-parts-are-passive-the-products-runners-run-them) and
[LS007](../live-sessions/DECISIONS.md#ls007--session-and-participants-the-only-things-a-product-and-its-ui-see).

**Context:** LS007 says a product sees `LiveSession` and `LiveParticipant`, fills `ILivePolicy` and `ILiveSignals`
and reads the events. None of these is on `modules/live/interface.txt`, so only calls, inside this repo, can do it.
The engine and the media plane a session needs are built inside `CallStack`.

**Decision:** Live's `[app]` interface gains the session (`LiveSession`, `LiveParticipant`, their views and ids), the
`live_event` set, the two ports and `LiveSignal`, and the data track's types (TC009). Its `[composition]` interface
gains `LiveHost`: the neutral part of `CallStack`'s composition (the media engine and its adapter, the lent
`LiveDevice`, and of `CallMediaPlane` only `LivePathsTransport` and the listen addresses: the rest of it is calls'
ranking inputs and stores) for a product to build once per device. The doorway routes an inbound hello by session id
to the product that registered the session, so products share one protocol and its wire. Calls builds its stack on
`LiveHost` and registers its sessions. Nothing else becomes public: legs, seats, the frame channel, the key ring and the path machine
stay hidden (LS007).

**Rationale:** LS001 made one engine so that a second product would not copy a third; it only helps a product that
can reach it. What LS007 already chose as the surface is small and neutral, so opening it costs little.

**Alternatives:** A product module inside this repo for each product (keeps the engine shut, but this repo would
then hold every product, and name them); widening the interface to everything calls includes today (42 headers;
LS007 exists to avoid that).

## LP002 — Signals can travel inside the session

**Date:** 2026-12-11  
**Status:** Accepted (Hongwei, 2026-12-11). Builds on LS001's ports and TC009's data track.

**Context:** A session's signals (a seat notice, a seat trouble, a refusal, a keyframe wanted, caps, and, with
LP003 and LP004, a key copy and a relay move) reach participants through the product's `ILiveSignals`. Calls has its
control lane for that. A product whose members join by a link has none.

**Decision:** Live offers `LiveInBandSignals`, an `ILiveSignals` that carries live's signals inside the session on
data channel 15, which is reserved for it. A product chooses it, or fills the port itself as calls does. A signal for
one participant goes to everyone (the data track has no addressee) and names its participant. Anything private to
that participant (a key copy, LP003) is sealed for them alone. A session that signals in band has no path before its
first one, so it starts on a relay seat the product names (`TakeSeat`). A pair, which needs signals to punch, is
reached from there by `MayMigrate(RelayToPair)` (open question 2).

Every in-band signal carries its sender's signature by its device key (ML-DSA), checked against the identity key the
participant was admitted with, over the session id and the signal's own number (no replay across sessions or in
time); a signal only one participant may send (the group's owner's move, a seat notice, a refusal) is taken only from
them. Nothing is resent: the data track repairs. A signal with its ML-DSA-65 signature fits one data-track message
(DESIGN § Signals inside the session: 728 bytes left for its body). For a product joined by a link, identity is trust
on first use: the link is the capability, and a key once admitted for an id is never replaced.

**Rationale:** The session already delivers bounded-reliable, sealed and repaired messages to its participants
(TC009). Using it for the session's own signals needs no new transport. The session's key seals for every member,
so it cannot say who sent a signal; the device's signature can, once for every reader. A product without a control lane then needs
nothing but a relay and a key to start.

**Alternatives:** Each such product writes its own signal transport (every one would copy the same codec); a
separate wire family on the relay's control channel (a mesh change for what the data track already does).

**Amended 2026-12-11 (Hongwei), as built in P2:** the class is `LiveInBand`, which a product starts with
`LiveSession::StartInBand`. A newcomer the link does not name is heard only once the relay says who publishes: the
relay forwards only the streams a seat subscribes and never announced its publishers, so the relay now announces
them (pp-cpp-mesh 13.5). Until the session subscribes announced streams and repairs its signal channel from sequence
1, a product's members are the ones its link names, each with the identity key it signs with (DESIGN § Signals
inside the session, *Who is heard*).

**Amended 2026-12-12, as built (joining in band):** a newcomer sends its identity key and a signed join ask; each
member's product admits or refuses it (`live_event::JoinAsked`, `LiveSession::AdmitJoiner` / `RefuseJoiner`), and a
refusal is signed and sent to it. Asking goes both ways, so a newcomer hears the members it was not told of ask too
(DESIGN § Joining in band).

## LP003 — Keys by epoch are live's

**Date:** 2026-12-11  
**Status:** Accepted (Hongwei, 2026-12-11). **Amends** LS001's settled question 1 ("the products mint and send keys … live holds the
ring and V068's hold"). Keeps [V002/V003](../p2p-av-calls/DECISIONS.md) (the smallest identity rotates on a
leave) while released apps expect it, then LS009 change 5's one owner rule, and [V068](../p2p-av-calls/DECISIONS.md#v068--a-rotations-minter-seals-with-the-new-key-once-the-others-hold-it)
(the minter seals with the new key once the others hold it), as rules of live.

**Context:** LS001 left minting with the products and rejected rotation in live because "it pulls calls' key store
in". The mechanism (who mints on a leave, the epoch numbers, sending a copy to each member, the resends at 2, 6 and
15 s, the hold) is the same for any product with members. Only where keys are stored and how a copy travels belong
to the product.

**Decision:** Live gets `LiveKeyEpochs`, part of the session. It mints the first key when the product says this
device starts the session, or takes the one the product hands it (a link's key). A participant is admitted with its
identity key. On a participant's `Remove` the minter mints the next epoch, sends each remaining participant a
`LiveKeyCopy` signal through `ILiveSignals`, and applies V068's hold before sealing with the new key. The minter
comes from the one owner rule `LiveGroupRelay` uses (LS009 change 5: the earliest joined), keeping V002/V003's
smallest identity while released apps that expect it are in range. The session resends a copy only to participants
not yet seen sealing under the new epoch; the schedule is the carrier's (calls: 2, 6 and 15 s; in band: none). Whether a leave rotates is policy (`ILivePolicy::RotateOnLeave`): calls says yes; a Tree session, and
any product that wants one key for the session, says no. Storage is a port (`ILiveKeyStore`), so calls keeps its
`ICallMediaKeyStore` rows behind it. The copy's privacy belongs to the signal carrier: calls' control lane is
end-to-end per device; `LiveInBand` wraps it for the participant with `MediaKeyWrap` under the pair's key
from their identities.

**Rationale:** The rule that keeps a leaver out is a property of the session, not of a call. One implementation keeps
it right in every product. The key store, the reason LS001 gave, stays out of live behind a port.

**Alternatives:** Keep LS001 (each product copies `CallMediaKeyExchange`'s 219 lines and its epoch rule); a library
function without state (the resends and the hold are state, and the session already owns the ring).

## LP004 — The group's relay is live's

**Date:** 2026-12-11  
**Status:** Accepted (Hongwei, 2026-12-11). **Amends** [LS009](../live-sessions/DECISIONS.md#ls009--one-state-machine-per-real-fact-planners-are-pure-functions-completions-carry-the-owners-epoch)'s
machine 4 ("the group's relay is calls' per group call"). Keeps the owner rule (the earliest joined) and the numbered
choice. V054's ranking and V050's planned hop stay calls'.

**Context:** Machine 4 has no states: the owner by a rule, and the latest `{version, relay}`, which members follow
and never step back from. With the move from a pair to a seat (`SoftMigrateLogic`: the earliest joined starts it)
and the hand-over when the owner leaves, it is the same for any session of three or more on one relay. Only which
relays are candidates and in what order is a product's choice, and `ILivePolicy::RelayCandidates` already asks for it.

**Decision:** Live gets `LiveGroupRelay`, part of the session, with everything machine 4 depends on today: the
`group` fact and the join order (given by the product, exactly as its records say), the owner rule, the numbered
moves (taken only from the owner, every one recorded), the hand-over, the owner gone with its relay and its probe
(S5e 6d, through a new reach port, `ILiveReach`), the owner's take and its tickets, and the start of the move from a
pair. Pair or relay becomes a projection of the path, and a group's failed pair waiting for the relay one rule of its
step table. A move travels as a `LiveRelayMove` signal; calls maps it to `call_group_relay`, unchanged. Calls keeps
the ranking (V054, V035), the planned hop (V050), guests and refusals, and admission, as `ILivePolicy` answers.

**Rationale:** LS009 made machine 4 a pure fact with one writer. Moving it does not change it, and the second product
gets the same guarantees (no step back, one owner) without copying `CallGroupRelay` and the parts of `CallHopPath`
that hold it. Moving it without the takes, the probe and the pick would split one fact across live and calls again,
and every move would cross the boundary twice.

**Alternatives:** Keep it calls' (a second group product copies the owner rule and the version); move the ranking
too (it reads contacts and reputation, which live does not know).

## LP005 — Calls moves in steps, wire and behaviour unchanged

**Date:** 2026-12-11  
**Status:** Accepted (Hongwei, 2026-12-11). As [LS003](../live-sessions/DECISIONS.md#ls003--neutral-names-in-live-wire-names-unchanged)
(neutral names, the wire unchanged).

**Decision:** Each of P1–P5 is one PR. Calls keeps every `call_*` message and byte, and maps live's new signals to
the messages it sends today. Each step's gate: the golden traces (`modules/calls/hub/tests/live_traces`) unchanged
or each difference explained, the comms lab's C1–C10 green, and a mixed-version call with the released apps. A step
that cannot keep a trace says why in its PR. This repository names none of its dependents: the outside product of
P2's lab scenario is a minimal one written for the lab.
