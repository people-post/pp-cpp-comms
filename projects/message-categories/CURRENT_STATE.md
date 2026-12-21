# Message categories — current state

**2026-12-21:** built on `feat/message-categories` (v0.46.0):

- the registry (`MessageKinds`), every kind declared; the derived tiers, ages, retry windows, seen retention and the
  timeline, news and wake predicate; the sender rule in the registry;
- a queued Fact of ours resent after a restart; a lane record tried for its kind's lifetime;
- `FactField` (per author, versioned) and the Fact rules;
- `relay_invite` as one state Fact, its Local pay lines, the per-device feature gate on the lane.

**Open:**

- pp-specs: a `device_features` bit for node-relay invites (MK008). Until then no later state of an invite is sent.
- A stream Fact that reached Failed (its five outbox attempts) is not resumed at a start; only queued ones are.
