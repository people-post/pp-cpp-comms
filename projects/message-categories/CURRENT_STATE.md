# Message categories — current state

**2026-12-21:** built on `feat/message-categories` (v0.46.0):

- the registry (`MessageKinds`), every kind declared; the derived tiers, ages, retry windows, seen retention and the
  timeline, news and wake predicate; the sender rule in the registry;
- a queued Fact of ours resent after a restart; a lane record tried for its kind's lifetime;
- `FactField` (per author, versioned) and the Fact rules;
- `node_invite` as one state Fact, its Local pay lines; its later states on the lane, sent (no gate: MK006 and MK008
  withdrawn in review).

**Behaviour changes** (release notes):

- Call signaling on the lane is taken up to 2 minutes old, its relay tier (it was 5 minutes): a call message that
  waited 2–5 minutes is dropped.
- A Fact's sender rule fails closed: a composition that does not bind a rule's port receives none of its kinds.

**Debt (next):** `node_invite`'s mechanism is the feature's own: its store fields, its hand-over marks, its resume at
start and its copies to our own devices live in `RelayInvites`. They are to be replaced by the Fact category's
service, which keeps the one store of every field, its version and its mark, and carries every Fact the stream's outbox
does not. The invite's wire and the facade stay. The marks' store format must not reach a released app first: the
service lands before the first app release that pins a comms with `node_invite`, or its change carries the migration.

**Phases:**

1. Kinds declared, derived values, the Fact rules, `node_invite` (this release).
2. The Fact service, shaped by two kinds at once (`node_invite`, `relay_grant`); their own send, mark, resume and
   own-device code goes.
3. The Ask helper, by the same test (two Asks; their own timeout and re-ask code goes).

A category mechanism is accepted when two kinds use it and their own send, retry and resume code is gone.

**Open:**

- A stream Fact that reached Failed (its five outbox attempts) is not resumed at a start; only queued ones are.
