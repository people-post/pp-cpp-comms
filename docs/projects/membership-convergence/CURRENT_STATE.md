# Membership convergence — current state

**Updated:** 2026-12-12
**Phase:** M1, the test bed. MC001–MC006 accepted (Hongwei, 2026-12-12).

Ordering and checkboxes: [PHASES.md](PHASES.md). Why: [DECISIONS.md](DECISIONS.md).

## Now

1. **M0 — the design (accepted 2026-12-12).** From Hongwei's direction of 2026-12-12 and a field report
   ([DESIGN § The field case](DESIGN.md#the-field-case)): the code paths are read and listed (F1–F10); which fired that
   day is inferred (no field logs exist); the test bed reproduces it.

2. **Review changes (2026-12-12):** MC005 reconciles against the session's set, joiners not yet decided included,
   also with liveness off; live gets the wanted set from calls. The proof goes to members only, is opaque to calls and
   bounded; a verified breach of V062 2 is refused by the coordinator, not labelled; labels-not-drops moved into M2.
   Typed screen fields. The older coordinator's roster is in the mixed-version run. MC004 is scoped to group calls on
   the hop, with jittered repairs and a seat takeover. Store-and-forward grants refresh at once (the mesh relays admit by contacts);
   stranger copies have global bounds. The stranger-copy catch-up asks a listed, granted member, never the stranger (her reply would wait
   behind the relay's stranger allowance). "Can't hear" reads the hop's publishers list: re-attach when the fault is
   ours, nothing when it is X's; re-subscribing alone is not a repair.

## Related

| Item | State |
|------|-------|
| Logs from the field case | None: the product collects no logs (Hongwei, 2026-12-12). Which path fired stays inferred; the test bed reproduces it |
| The released builds | Backport agreed (Hongwei, 2026-12-12): the release line takes M2 (logic plus the four tile labels and their copy) and MC001 2 and 6; M3–M5 reach users by pin move |
