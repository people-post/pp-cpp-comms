# Message categories — decisions

Prefix **MK**. Status in [CURRENT_STATE.md](CURRENT_STATE.md); the architecture in
[docs/architecture/MESSAGE_CATEGORIES.md](../../docs/architecture/MESSAGE_CATEGORIES.md).

---

## MK001 — Four categories, every kind declared

**Date:** 2026-12-21
**Status:** Accepted 2026-12-21: direction Hongwei's, text settled in review; built in v0.46.0.
**Decision:** A system message kind is a Signal (fresh or lost), an Ask (a machine question and its answer), a Fact
(arrives or expires at its lifetime, applied once or again to the same effect) or a Local line (never sent). Each kind
declares its category, audience, one lifetime and a sender rule, in one registry (`MessageKinds`). A kind that is not
declared is not sent, and the receiver refuses it from a family that declares its kinds. Released kinds keep their wire
bytes. A control type's name is never reused: a retired type stays listed in the registry as retired, and the registry
test fails on a kind declared under a retired name. Retired now: the control-lane `relay_invite`, `relay_invite_ack`
and `relay_invite_end` (MK007).
**Rationale:** Each feature had chosen its own tier, age, retry window and timeline rule; two of those choices were
bugs (a hidden Fact not resent after a restart, a week-lane record tried for two minutes). A reused name would be read
by apps out there by its old meaning.

## MK002 — How a kind travels is derived

**Date:** 2026-12-21
**Status:** Accepted 2026-12-21: direction Hongwei's, text settled in review; built in v0.46.0.
**Decision:** From the declaration: the carrier (lane for Signals, Asks and no-line Facts; stream for a Fact with a
line or one released apps read there), the relay's `ttl_s` (the smallest fixed tier not shorter than the lifetime, else
the full window), the age a receiver takes it at, how long its sender tries, how long its id is remembered, whether it
is in a chat's timeline, news, quiet, and whether it may wake. The fixed tiers stay (an exact value would fingerprint
the sender).
**Consequence:** a call's lane signaling is taken up to 2 minutes old (it was 5), as its relay tier already was; a
call message that waited 2–5 minutes is now dropped. Landed as its own commit, with its test.

## MK003 — A state Fact: a subject and one versioned field per author (withdrawn); the stale rule

**Date:** 2026-12-21
**Status:** The state-Fact rule withdrawn, 2026-12-21, with its only use (MK007: the relay holds membership, pp-specs
NODE_RELAY_RECORDS.md § Membership); `FactField` is deleted. The stale rule stands (built v0.46.0).
**Decision (withdrawn):** ~~A state Fact names its subject and carries one field per author: a state and a version the
author raises. A receiver keeps the highest version per field; two authors are two fields.~~
**Decision (stands):** A Fact something can become of later says how a device that missed it learns it.
**Stale-safe** is the only way built: the service where the Fact is acted on refuses a stale one, and the line then
says so.
**Rationale:** A device that missed what became of a Fact settles without ordering guarantees from the carrier. The
versioned fields existed for an invite's later states between the apps; with membership held at the relay there are
none.

## MK004 — Fact rules

**Date:** 2026-12-21
**Status:** Accepted 2026-12-21: direction Hongwei's, text settled in review; built in v0.46.0. The lane-arrival and
hand-over text withdrawn, 2026-12-21, with its only use (MK007): ~~on the lane a Fact has arrived once it is handed to
the relay, which keeps it for its tier; across a restart the sender keeps a mark per field of its own, "handed over at
version n" (`HandOverMark`), and at a start sends the kept state when the mark is behind~~. The rest stands.
**Decision:** A Fact with a line rides the stream: held, retried, resent after a restart and mirrored to our other
devices as any message of ours, for its lifetime. A Fact with no line rides the lane. An app that doesn't know a lane
kind drops it unseen, so a no-line kind needs nothing more. A kind with a line carries a fallback text. On the lane a
Fact's sender tries for the kind's lifetime while the app runs. A no-line Fact to our own devices rides the lane too. A
Fact is never held as a stranger's message and never charged. The receiver refuses a sender its rule does not allow, and
fails closed: a rule it cannot check (its port not bound) refuses. A Fact with no line never wakes. A Fact's line is in
its own direct chat; elsewhere it shows as a Local line its receiver wrote.

## MK005 — Local lines are derived, with deterministic ids

**Date:** 2026-12-21
**Status:** Accepted 2026-12-21: direction Hongwei's, text settled in review; built in v0.46.0.
**Decision:** A Local line is written from what a device reads, with an id derived from its type and subject
(`LocalLineId`), only when its fact is new to the chat. An account-scoped line is derivable on every device of the
account (two devices that read the same answers write the same lines). Device-scoped lines are named as the exception:
a send or receive failure, a chat held for a stranger, a group's owner unreachable, a group forked.

## MK006 — Feature gates (withdrawn)

**Date:** 2026-12-21
**Status:** Withdrawn in review, 2026-12-21. A released app drops a lane message that no family of its own owns, unseen,
so a no-line Fact needs no gate (MK004). Nothing of it is built.

## MK007 — The node relay invite: one opening; the relay holds membership

**Date:** 2026-12-21
**Status:** Accepted 2026-12-21: the relay holds membership (Hongwei); built in v0.47.0. Rewritten 2026-12-21 (v0.47.0)
after pp-specs moved membership to the relay (NODE_RELAY_RECORDS.md § Membership): the first text — one state Fact with
the owner's and the invitee's versioned fields, its later states on the lane — is withdrawn with its code.
**Decision:** `node_invite` is one opening: a line in the 1:1 chat on the stream, stale-safe, with Join / Not now on
the invitee's line and a fallback text. Its sender rule and audience are a contact. Nothing else travels between the
apps: the relay holds membership. The owner's line reads waiting → joined → ended: joined when its relay's
`account_card` knows the invitee (read in the relay check it already runs), ended when the owner revoked it at the
relay or it ran out unjoined. The invitee's Join asks the relay first and is refused, with a line, for an invite the
relay no longer takes; "Not now" hides the card on that device only, nothing sent; a relay's `"membership": "revoked"`
drops the relay at once and ends the line. There is no "declined" on the owner's line and no renewal. The control-lane
`relay_invite`, `relay_invite_ack` and `relay_invite_end` stay retired (MK001); so are the later states v0.46.0 sent,
taken and dropped when they still arrive. The revoke of an invitee no longer invitable stays. The invitee's payment
lines (the card, payment seen, paid time ending, the node stopping) are account-scoped Local lines in its chat with the
owner. The rows hold data, never words (pp-specs cpp-source-layout CS026, draft): the app reads them with
`ReadNodeRelayLine` and words them; delivery declares no text keys. The opening's fallback stays a plain English
constant on the wire, for released apps.
**Rationale:** The relay is where membership is decided; two apps keeping a copy of it in sync duplicated what the
relay answers, with its own store, marks and resends.

## MK008 — The node-relay invites bit (withdrawn)

**Date:** 2026-12-21
**Status:** Withdrawn in review, 2026-12-21, with MK006: no gate, so no `device_features` bit is asked of pp-specs.

## MK009 — An unknown kind shows by its fallback, or not at all

**Date:** 2026-12-22
**Status:** Accepted (Hongwei, 2026-12-22).
**Decision:** A system kind this build does not declare is shown by its fallback text, as before. One that carries no
fallback text (empty or white space) is not shown: no line, not counted unread, not previewed or notified, and it never
wakes. A message that names no kind (an ordinary one, or a System message without a `control_type`) is untouched. The
timeline rule gives the whole answer (`InTimeline`, `HiddenInDirectThread`, `QuietByKind`, `MayWakeByKind`, through
`UnknownKindWithoutFallback`), so a store that asks it needs nothing kind-specific; a row an older build stored is
hidden by the same rule.

On receipt, in a 1:1 chat or a group, such a message is dropped unseen once its copy is acknowledged. Nothing of its
body is kept. Its seq is closed as empty (`empty_closed_seqs`), as a refused message's is: sync does not wait on it, and
a resend is a late fill, dropped again, not a rewind that would latch a private chat as compromised. The closed seq is
the stream's form of the id a lane record leaves. A build that later learns the kind takes a copy of that seq as a late
fill, but gap sync never asks for a closed seq: a kind that needs its records on every device brings its own catch-up.

A stream kind with a line always carries a fallback text, for as long as it is declared, released or not: a build older
than the kind would hide it otherwise. `released` no longer excuses a fallback. The only exceptions are the eight kinds
released before this decision (`group_invite`, `call_summary`, `initiation_offer`, `initiation_accept`,
`charge_required`, `promise_offer`, `promise_accept`, `promise_outcome`): every build that hides an unknown kind
declares them. That list is closed. The registry test holds both rules.

Receiving side only: no wire change, no new field, nothing a sender does differently.

**Known limit:** the closed-as-empty list has no cap. One entry is one 64-bit seq in the pair's stored sync state, held
for that pair's epoch. A contact can already grow it with refused messages; MK009 adds no new way to grow it, but a
newer app's many no-fallback records would grow it faster. Holding those seqs as ranges is noted for later
(CURRENT_STATE.md § Open).
**Rationale:** A newer app's no-line record that rides the stream (a kind an older build cannot route to the lane) would
otherwise show as an empty line, count unread and wake the reader. Hiding it costs a build nothing it could have shown;
a record meant to be seen carries its fallback.
