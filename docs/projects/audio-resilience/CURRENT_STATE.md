# Audio resilience — current state

<!-- Moved here with the comms modules, 2026-12-06; earlier history is in the repository it came from. -->

**As of:** 2026-12-12

Design reshaped for this repository (AR007–AR010, AR006 accepted as the core): the session a product owns, without
CallKit, is the baseline; certainty comes from our own tests and phones, never from logs of people's phones; the test
bed comes first, then the matrix, then reconciliation and the fixes. **No build phase started.** Next: review of the
reshape and the Android device baseline (ar0's last boxes), then ar1.

## Landed

| Item | State |
|------|-------|
| ar0 docs | README / DESIGN / DECISIONS / PHASES / CURRENT_STATE; reshaped 2026-12-12 |

## Related work

| Item | State |
|------|-------|
| Draft #9: an ended call's stuck audio thread no longer keeps the mic (`MediaDeviceArbiter::LetGo` at the slow-join warning), with `media_engine_redial_test` and two arbiter tests | Draft; its test joins the matrix in ar2, its fix is re-evaluated in ar3 |
| Device check list baseline (Android) | Not run. Ready: the Moto (Android 9) and a tablet (Android 8.1) on USB, logs captured per step; needs a person at the phones to listen and act. Steps 3 and 5 wait for a SIM and a Bluetooth headset |
| The mic gap after a failed voice-pair attempt (DESIGN § Findings) | Recorded 2026-11-29; the test that showed it waits for the kept mic; the fix is ar3's |
| Set-once audio state (DESIGN § Findings, 2026-12-01) | Recorded; the cases are ar2's, the fix (reconciliation) ar3's |
| Findings outside this repository (DESIGN § Findings, handed to their owners) | To hand over with the reshape's review |
