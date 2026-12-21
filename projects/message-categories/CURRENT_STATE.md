# Message categories — current state

**2026-12-21:** built on `feat/message-categories` (v0.46.0):

- the registry (`MessageKinds`), every kind declared; the derived tiers, ages, retry windows, seen retention and the
  timeline, news and wake predicate; the sender rule in the registry;
- a queued Fact of ours resent after a restart; a lane record tried for its kind's lifetime;
- `FactField` (per author, versioned) and the Fact rules;
- `relay_invite` as one state Fact, its Local pay lines; its later states on the lane, sent (no gate: MK006 and MK008
  withdrawn in review).

**Open:**

- A stream Fact that reached Failed (its five outbox attempts) is not resumed at a start; only queued ones are.
