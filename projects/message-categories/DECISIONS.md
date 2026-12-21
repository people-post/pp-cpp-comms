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
bytes.
**Rationale:** Each feature had chosen its own tier, age, retry window and timeline rule; two of those choices were
bugs (a hidden Fact not resent after a restart, a week-lane record tried for two minutes).

## MK002 — How a kind travels is derived

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** From the declaration: the carrier (lane for Signals, Asks and no-line Facts; stream for a Fact with a
line or one released apps read there), the relay's `ttl_s` (the smallest fixed tier not shorter than the lifetime, else
the full window), the age a receiver takes it at, how long its sender tries, how long its id is remembered, whether it
is in a chat's timeline, news, quiet, and whether it may wake. The fixed tiers stay (an exact value would fingerprint
the sender).
**Consequence:** a call's lane signaling is now taken up to 2 minutes old (it was 5), as its relay tier already was.

## MK003 — A state Fact: a subject and one versioned field per author

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** A state Fact names its subject and carries one field per author: a state and a version the author
raises. A receiver keeps the highest version per field; two authors are two fields. Each state-Fact kind declares one
stale rule: **catch-up** (its current state is sent when a device first shows the feature) or **stale-safe** (the
service where the Fact is acted on refuses a stale one, and the line then says so).
**Rationale:** Copies that arrive late, twice or out of order, and a device that missed one, settle without ordering
guarantees from the carrier.

## MK004 — Fact rules

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** A Fact with a line rides the stream: held, retried, resent after a restart and mirrored to our other
devices as any message of ours, for its lifetime. To our own devices on the week lane, a no-line Fact is its second
carrier. A Fact is never held as a stranger's message and never charged. The receiver refuses a sender its rule does
not allow. A Fact with no line never wakes. A Fact's line is in its own direct chat; elsewhere it shows as a Local
line its receiver wrote.

## MK005 — Local lines are derived, with deterministic ids

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** A Local line is written from what a device reads, with an id derived from its type and subject
(`LocalLineId`), only when its fact is new to the chat. An account-scoped line is derivable on every device of the
account (two devices that read the same answers write the same lines). Device-scoped lines are named as the exception:
a send or receive failure, a chat held for a stranger, a group's owner unreachable, a group forked.

## MK006 — Feature gates: per feature, per device, at send time

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** A kind an older app does not read declares the feature its later states wait for. A feature is one bit
in the card's `device_features` (one bit per feature, not per kind), read for each device at send time. Gated states
ride the lane, which addresses devices one by one; the stream cannot (every device of a chat shares one numbering), so
a no-line Fact is never on the stream. An older device gets no gated Fact; the line it shows is the kind's fallback
text, which names neither the reader nor the sender, and never changes. A feature with no bit assigned is pending:
nothing gated on it is sent.
**Rejected:** a bit per kind; reading the account's features as a whole (one old device would hold back the rest, or
an old device would be claimed for); new `device_features` bits from this repository (pp-specs owns the field).

## MK007 — The node relay invite is one state Fact (ND004)

**Date:** 2026-12-21
**Status:** Proposed (in review with the pull request that builds it).
**Decision:** `relay_invite` is one Fact kind. Its subject is the relay and the invitee; the owner's field (issued,
renewed, ended, revoked) and the invitee's (accepted, declined) are separate. The opening is a line in the 1:1 chat on
the stream, with Join / Not now on the invitee's line and a fallback text; later states ride the lane to devices with
the feature and fill the kept invite. It is stale-safe: a Join asks the relay first and is refused, with a line, for an
invite the relay no longer takes. The control-lane `relay_invite`, `relay_invite_ack` and `relay_invite_end` and the
sweep's resend are removed without compatibility (no app released them); the renewal window and the revoke of an
invitee no longer invitable stay. The invitee's payment lines (the card, payment seen, paid time ending, the node
stopping) are account-scoped Local lines in its chat with the owner.
**Rationale:** The invite's delivery receipt is its line's delivery state; an ack and a daily resend duplicated what
the stream already guarantees.

## MK008 — The node-relay invites bit, pending at pp-specs

**Date:** 2026-12-21
**Status:** Proposed to pp-specs.
**Decision:** The feature `node_relay_invites` needs one `device_features` bit: "reads `relay_invite`'s later states —
renewed, ended, revoked, and the invitee's answer — on the control lane." The next free bit is 2. Until pp-specs
assigns it, the gate is a named constant with no bit (`kNodeRelayInvitesFeature`): no renewal, end or answer is sent,
and the relay's refusal (MK007's stale-safe Join) is what a device learns an end from. An invite then lasts its 90 days
on the invitee's side.
