# Audio resilience — current state

<!-- Moved here with the comms modules, 2026-12-06; earlier history is in the repository it came from. -->

**As of:** 2026-12-12

Design reshaped for this repository (AR007–AR010, AR006 accepted as the core): the session a product owns, without
CallKit, is the baseline; certainty comes from our own tests and phones, never from logs of people's phones; the test
bed comes first, then the matrix, then reconciliation and the fixes. **ar1 in progress** (the test bed): the fault
backend (B3), the hearing check (B1) and iOS's session logic behind its port are in; next Android's, the
emulator and the ledger. No device baseline is run (Hongwei,
2026-12-12): the rules keep their evidence levels, and their variants are what the code is tested against.

## Landed

| Item | State |
|------|-------|
| ar0 docs | README / DESIGN / DECISIONS / PHASES / CURRENT_STATE; reshaped 2026-12-12 |
| ar1 fault backend (B3) | `media/testing/FaultDeviceBackend` (`pp_media_testing`) with its own tests; nothing in the engine changed |

## Related work

| Item | State |
|------|-------|
| Draft #9: an ended call's stuck audio thread no longer keeps the mic (`MediaDeviceArbiter::LetGo` at the slow-join warning), with `media_engine_redial_test` and two arbiter tests | Draft; its test joins the matrix in ar2, its fix is re-evaluated in ar3 |
| Device check list baseline (ar0) | Not run, by decision (Hongwei, 2026-12-12): the rules stay at their evidence levels and the code is tested against their variants |
| The mic gap after a failed voice-pair attempt (DESIGN § Findings) | Recorded 2026-11-29; the test that showed it waits for the kept mic; the fix is ar3's |
| Set-once audio state (DESIGN § Findings, 2026-12-01) | Recorded; the cases are ar2's, the fix (reconciliation) ar3's |
| Findings outside this repository (DESIGN § Findings, handed to their owners) | To hand over with the reshape's review |
