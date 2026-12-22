# Records off the network — decisions

Prefix **RO**. Proposed 2026-12-22, from the dependency graph the project agreed on that day (step 1). Context:
[DESIGN](DESIGN.md).

---

## RO001 — Records name their network needs as ports; one module binds them

**Date:** 2026-12-22
**Status:** Proposed

**Decision:** content, conversation, delivery, messaging and account include neither Amp nor mesh proper. What they
need done on the network is a port in their own words ([DESIGN § The ports](DESIGN.md#the-ports)). The module
`net_binding` builds those ports from the running mesh and hands them to the hubs as one bundle; the app builds it.

**Rationale:** a record's job (what a message, a contact, a relay is) is not stated in Amp's or the mesh's words, so by
the graph's rule it does not depend on them. One binding place makes the network replaceable and the records
checkable alone.
**Alternatives:** a binding folder per module (several places to check and replace); keeping the transports in
records behind the existing interfaces (the interfaces are right, the includes are not).

---

## RO002 — Records name four lanes; the binding maps them to Amp's classes

**Date:** 2026-12-22
**Status:** Proposed

**Decision:** `Lane { Messages, RelayService, WantedFile, Catchup }` in delivery's types; each port states its lane.
`net_binding` maps every lane to Amp's traffic class (today: Messages, Control, ForegroundTransfer, Background) with a
switch that has no default, so a lane without a class fails the build.

**Rationale:** TC001 has the product name its channels' class; that naming is records' job, the class and its
scheduling are Amp's. Records use four of the eight classes, so the lane is their own word, not a copy.
**Alternatives:** Amp's class in records (records depend on Amp); a shared word in a lower repo (its other users have
no such traffic; ruled out 2026-12-22).

---

## RO003 — The mesh's vocabulary that arrives through the ground stays until the identity step

**Date:** 2026-12-22
**Status:** Proposed

**Decision:** step 1 takes Amp and mesh proper out of records. The mesh's vocabulary (`mesh/types`: directory hits,
contact id kinds, relay names) that records receive from pp-cpp-core's own types stays; its direct includes in records
sit on a named list that only shrinks, and it leaves with the identity step, in core and records together. A new
entry on the list needs a stated reason, next to the entry.

**Rationale:** core's contacts and directory clients carry those words; `ContactIdKind` is in 26 records files and
`DirectoryHit` in 20. A records-own copy now would convert at every core call and repeat the names beside core's.
**Alternatives:** comms' own directory types now (a copy of core's, converted at each call).

---

## RO004 — The network's own state is the app's, not records'

**Date:** 2026-12-22
**Status:** Proposed

**Decision:** the mesh's reachability, its probe and UPnP mapping, its link count, its last start error and the relays'
load leave the conversations facade, and so do its "warm" and "retry dial" calls (they become an opened chat,
`NoteDirectChat(…, Opened)`). The app reads the network's state from the mesh owner it holds; the reachability
event's home is `HubMeshOwner::SetOnReachabilityUpdated`, which the mesh owner fires itself. The facade keeps them,
deprecated by their doc comments, until the app has moved (phase R4). The status line's state
(`SetOnLinkStateChanged`, delivery's `LinkStatus::State`) is the records' own and stays.

As built (R4): the retry is not an opened chat. It is its own event, `NoteDirectChat(…, RetryAsked)` (the facade's
`NoteRetryAsked`): an opened chat keeps to a failed dial's backoff, and a retry, which option (a) offers while
`Waiting`, must not.

**Rationale:** none of them is a record's job; the hub only forwarded them, which tied the facade to the mesh's types.
**Alternatives:** a records port for network status (records would carry what they never use).

---

## RO005 — What the app sees of a peer's link and our audience is in records' words

**Date:** 2026-12-22
**Status:** Proposed

**Decision:** the thread's peer-link view says `PeerLinkPhase { Unavailable, Idle, Reaching, Linked }`, and the
settings say `Audience { Everyone, Contacts }`; `net_binding` maps the mesh's link phases and audiences. The mesh's
types stay on the facade, deprecated, until the app has moved.

**Rationale:** the chat shows whether a peer is linked; how the mesh dials, punches or backs off is not the chat's.

---

## RO006 — The real-network tests move with the binding

**Date:** 2026-12-22
**Status:** Proposed

**Decision:** every test that runs over a real Amp moves to `net_binding`'s tests and stays in the default run;
records' tests run on fakes of the ports. No test is dropped.

**Rationale:** each repo, and each module, tests what it owns: the wire behaviour belongs to the binding, the record's
logic to the records.
