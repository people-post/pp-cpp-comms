# Membership convergence — current state

**Updated:** 2026-12-12
**Phase:** M0. MC001–MC006 proposed, waiting for Hongwei's review.

Ordering and checkboxes: [PHASES.md](PHASES.md). Why: [DECISIONS.md](DECISIONS.md).

## Now

1. **M0 — the design.** Proposed from Hongwei's direction of 2026-12-12 and a field report
   ([DESIGN § The field case](DESIGN.md#the-field-case)): the code paths are read and listed (F1–F10); which fired that
   day waits for logs ([DESIGN § Logs that tell](DESIGN.md#logs-that-tell)).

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
| Logs from the field case (the owner's device and one member who did not hear her) | Asked for |
| The released builds | Have every finding; the fixes reach them only through a release that takes these phases. Proposed for the release line (Hongwei decides): M2 only (no wire, small, fixes the visible split; with the labels in M2 it is logic plus four tile labels and their copy in the release's screens), optionally MC001 2 and 6; M3–M5 by pin move |
