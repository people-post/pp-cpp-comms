# Message categories — current state

**2026-12-21:** built on `feat/message-categories` (v0.46.0):

- the registry (`MessageKinds`), every kind declared; the derived tiers, ages, retry windows, seen retention and the
  timeline, news and wake predicate; the sender rule in the registry;
- a queued Fact of ours resent after a restart; a lane record tried for its kind's lifetime;
- `node_invite` and its Local pay lines.

**2026-12-21:** on `feat/relay-membership` (v0.47.0, after pp-specs moved membership to the relay,
NODE_RELAY_RECORDS.md § Membership): `node_invite` is the opening only (MK007 rewritten). Deleted: its later states,
`FactField` and its hand-over marks, the outbox's hand-over report, the resume at start, the copies to our own devices,
the renewal sweep and the invite's answer. The owner reads joined from its relay's `account_card`; the invitee drops a
relay that says `"membership": "revoked"` on a `poll_inbox`, `pay-quote` or status answer (pp-cpp-core v7.12.0). The
invite and pay rows hold data only (`ReadNodeRelayLine`); delivery's text keys are gone.

**2026-12-22:** on `feat/node-owner-status` (v0.49.0): the owner reads who joined, and who was revoked, from its relay's
`owner-members` (one call per relay, the same on every device of the owner) in place of one `account_card` per invite;
a revoke made on one device now ends the line on the others.

**2026-12-22:** on `feat/unknown-kind-hidden`: a system kind this build does not know, with no fallback text, is no
line and is dropped unseen with its seq consumed (MK009); every stream kind with a line carries a fallback but eight
released before it (a closed list, in the registry test).

**Behaviour changes** (release notes):

- Call signaling on the lane is taken up to 2 minutes old, its relay tier (it was 5 minutes): a call message that
  waited 2–5 minutes is dropped.
- A Fact's sender rule fails closed: a composition that does not bind a rule's port receives none of its kinds.
- v0.47.0: the owner's node invite line has no "declined" (it reads waiting, joined or ended); invites are no longer
  renewed (one lasts its 90 days); "Not now" hides the invite on that device only.
- v0.47.0: the node invite and pay rows carry no words: no text, no action labels, no text keys. The app words them
  from `ReadNodeRelayLine`.
- MK009: a system message of a kind this build does not know and with no fallback text is no longer shown as an empty
  line, counted unread or woken for; it is dropped unseen. One with a fallback text shows by it, as before.

**Debt (next):** the Fact service lost its first kind: `node_invite` keeps no state to sync. A shared mechanism waits
for two kinds that need it (`relay_grant` and one more); until then none is built.

**Phases:**

1. Kinds declared, derived values, the Fact rules, `node_invite` (this release).
2. The Fact service, shaped by two kinds at once; their own send, mark, resume and own-device code goes. `node_invite`
   is no longer one of them (its state moved to the relay, v0.47.0).
3. The Ask helper, by the same test (two Asks; their own timeout and re-ask code goes).

A category mechanism is accepted when two kinds use it and their own send, retry and resume code is gone.

**Open:**

- A stream Fact that reached Failed (its five outbox attempts) is not resumed at a start; only queued ones are.
- The closed-as-empty seqs (`empty_closed_seqs`) have no cap (MK009 § Known limit): hold them as ranges, since a run of
  hidden or refused records is mostly contiguous. Later, not in MK009's change.
