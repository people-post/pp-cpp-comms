# Membership convergence — current state

**Updated:** 2026-12-13
**Phase:** M1, the test bed (in review). MC001–MC006 accepted (Hongwei, 2026-12-12).

Ordering and checkboxes: [PHASES.md](PHASES.md). Why: [DECISIONS.md](DECISIONS.md).

## Now

1. **M0 — the design (accepted 2026-12-12).** From Hongwei's direction of 2026-12-12 and a field report
   ([DESIGN § The field case](DESIGN.md#the-field-case)): the code paths are read and listed (F1–F10); which fired that
   day is inferred (no field logs exist); the test bed reproduces it.

2. **Narrowed (Hongwei, 2026-12-13: code quality over features that do not fit).** MC002 carries the caller's copy
   state, not a proof; a device behind catches up through the group's own path, and the guest rule stays with the
   bringer's device and the owner and admins (no coordinator refusal, no Refused state). MC001 keeps 2, 5 and 6; the
   owner's resend set, held stranger copies and grant resends are dropped. MC004 keeps "Can't hear" and the
   coordinator's "gone", without a path repair of its own. Six phases become five (M4 was the proof).

3. **M1 — the test bed.** The bed holds N call stacks with a switchboard; F6–F9 are known reds with their
   expected symptoms. Its seeded drops found a case the design missed: a device that misses X's accept and every
   roster naming X plays X with no tile (7 of 20 seeds). MC005 as written would have made that "can't hear X";
   amended instead (Hongwei, 2026-12-13): X's own frames under the current key are X's join (MC003 5).

## Related

| Item | State |
|------|-------|
| Logs from the field case | None: the product collects no logs (Hongwei, 2026-12-12). Which path fired stays inferred; the test bed reproduces it |
| The released builds | Backport agreed (Hongwei, 2026-12-12): the release line takes M2 (logic plus the tile labels and their copy: Member, Guest, Unverified) and MC001 2 and 6; M3–M4 reach users by pin move |
