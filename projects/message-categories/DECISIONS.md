# Message categories — decisions

Prefix **MK**. Status in [CURRENT_STATE.md](CURRENT_STATE.md); the architecture in
[docs/architecture/MESSAGE_CATEGORIES.md](../../docs/architecture/MESSAGE_CATEGORIES.md).

---

## MK001 — Four categories, every kind declared

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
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
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** From the declaration: the carrier (lane for Signals, Asks and no-line Facts; stream for a Fact with a
line or one released apps read there), the relay's `ttl_s` (the smallest fixed tier not shorter than the lifetime, else
the full window), the age a receiver takes it at, how long its sender tries, how long its id is remembered, whether it
is in a chat's timeline, news, quiet, and whether it may wake. The fixed tiers stay (an exact value would fingerprint
the sender).
**Consequence:** a call's lane signaling is taken up to 2 minutes old (it was 5), as its relay tier already was; a
call message that waited 2–5 minutes is now dropped. Landed as its own commit, with its test.

## MK003 — A state Fact: a subject and one versioned field per author

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** A state Fact names its subject and carries one field per author: a state and a version the author
raises. A receiver keeps the highest version per field; two authors are two fields. A state-Fact kind says how a
device that missed a state learns it. **Stale-safe** is the only way built: the service where the Fact is acted on
refuses a stale one, and the line then says so.
**Rationale:** Copies that arrive late, twice or out of order, and a device that missed one, settle without ordering
guarantees from the carrier.

## MK004 — Fact rules

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** A Fact with a line rides the stream: held, retried, resent after a restart and mirrored to our other
devices as any message of ours, for its lifetime. A Fact with no line rides the lane. An app that doesn't know a lane
kind drops it unseen, so a no-line kind needs nothing more. A kind with a line carries a fallback text. On the lane a
Fact has arrived once it is handed to the relay, which keeps it for its tier; its sender tries for the kind's lifetime
while the app runs. Across a restart the sender keeps a mark per field of its own, "handed over at version n"
(`HandOverMark`), and at a start sends the kept state when the mark is behind; there is no ack and no sweep. A no-line
Fact to our own devices rides the lane too. A Fact is never held as a stranger's message and never charged. The receiver
refuses a sender its rule does not allow, and fails closed: a rule it cannot check (its port not bound) refuses. A Fact
with no line never wakes. A Fact's line is in its own direct chat; elsewhere it shows as a Local line its receiver
wrote.

## MK005 — Local lines are derived, with deterministic ids

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** A Local line is written from what a device reads, with an id derived from its type and subject
(`LocalLineId`), only when its fact is new to the chat. An account-scoped line is derivable on every device of the
account (two devices that read the same answers write the same lines). Device-scoped lines are named as the exception:
a send or receive failure, a chat held for a stranger, a group's owner unreachable, a group forked.

## MK006 — Feature gates (withdrawn)

**Date:** 2026-12-21
**Status:** Withdrawn in review, 2026-12-21. A released app drops a lane message that no family of its own owns, unseen,
so a no-line Fact needs no gate (MK004). Nothing of it is built.

## MK007 — The node relay invite is one state Fact

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** `node_invite` is one Fact kind. Its subject is the relay and the invitee; the owner's field (issued,
renewed, ended, revoked) and the invitee's (accepted, declined) are separate. Its sender rule is a contact; its audience
is both, so a later state also goes to the sender's own other devices: the owner's see the end and the answer, the
invitee's stop offering Join. The opening is a line in the 1:1 chat on the stream, with Join / Not now on the invitee's
line and a fallback text; the later states (renewed, ended, revoked, the answer) ride the lane, are sent from this
release on, and fill the kept invite. It is stale-safe: a Join asks the relay first and is refused, with a line, for an
invite the relay no longer takes. The control-lane `relay_invite`, `relay_invite_ack` and `relay_invite_end` and the
sweep's resend are removed. The 1.2 release candidates carry those lane types, which is why the kind takes a new name;
no compatibility with them is kept, and their names are retired (MK001). The renewal window and the revoke of an invitee
no longer invitable stay. The invitee's payment lines (the card, payment seen, paid time ending, the node stopping) are
account-scoped Local lines in its chat with the owner.
**Rationale:** The invite's delivery receipt is its line's delivery state; an ack and a daily resend duplicated what
the stream already guarantees.

## MK008 — The node-relay invites bit (withdrawn)

**Date:** 2026-12-21
**Status:** Withdrawn in review, 2026-12-21, with MK006: no gate, so no `device_features` bit is asked of pp-specs.
