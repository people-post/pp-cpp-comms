# Audio resilience — current state

<!-- Moved here with the comms modules, 2026-12-06; earlier history is in the repository it came from. -->

**As of:** 2026-12-12

Design reshaped for this repository (AR007–AR010, AR006 accepted as the core): the session a product owns, without
CallKit, is the baseline; certainty comes from our own tests and phones, never from logs of people's phones; the test
bed comes first, then the matrix, then reconciliation and the fixes. **ar1 in progress** (the test bed): the fault
backend (B3), the hearing check (B1), iOS's and Android's session logic behind their ports (B4) and the emulated iPhone
and Android phone are in; their first cases found seven gaps (DESIGN § Findings, G1–G7, skipped until ar3). The audio
devices are out of the engine, in `AudioIo` (AR011, accepted 2026-12-12), and `audio_io_test` and `android_phone_test`
drive them alone. The cross-call ledger (B2) reads what can outlive a call; I3 holds after a call on each emulated
phone. The invariants have gtest predicates (`testing/Expectations.h`). ar1's items are all in; next: the matrix (ar2).
No device baseline is run (Hongwei, 2026-12-12): the rules keep their evidence levels, and their variants are what the
code is tested against.

## Landed

| Item | State |
|------|-------|
| ar0 docs | README / DESIGN / DECISIONS / PHASES / CURRENT_STATE; reshaped 2026-12-12 |
| ar1 fault backend (B3) | `media/testing/FaultDeviceBackend` (`pp_media_testing`) with its own tests; nothing in the engine changed |
| ar1 hearing check (B1) | `HearingMeter`, `MediaEngine::SetHearingCheck`, `AudioCallRig`; off unless asked |
| ar1 session ports (B4) | `IosAudioSession` / `AndroidAudioSession` over their OS ports, behind `AudioSessionPlatform`; behaviour-neutral moves |
| ar1 emulated iPhone (B4) | `EmulatedIosPhone`, `PhoneCallRig`, `ios_phone_test` (41 cases; G1–G3 skipped) |
| ar1 emulated Android phone (B4) | `EmulatedAndroidPhone` (A1–A9 with a switch per variant; A5 is the host's), `AudioIoRig`, `android_phone_test` (20 cases; G4–G7 skipped) |
| ar1 cross-call ledger (B2) | `CrossCallLedger` (`pp_media_testing`): every entry of DESIGN § Cross-call state that is read, `WaitForFreshLedger`; `cross_call_ledger_test` (8 cases) |
| ar1 gtest helpers | `Hears` / `BothHear` (I1), `CleanSlate` (I3), `NoHostageDevices` (I4) in `testing/Expectations.h`; `expectations_test` (3 cases) |
| ar1 audio I/O (AR011) | `media/AudioIo` owns the devices, `MediaEngine` the data flow; behaviour-neutral move; `audio_io_test` (16 cases: devices, voice pair and its fallback, no mic, starvation, reopen, route change, an iPhone call's take) |

## Related work

| Item | State |
|------|-------|
| Draft #9: an ended call's stuck audio thread no longer keeps the mic (`MediaDeviceArbiter::LetGo` at the slow-join warning), with `media_engine_redial_test` and two arbiter tests | Draft; its test joins the matrix in ar2, its fix is re-evaluated in ar3 |
| Device check list baseline (ar0) | Not run, by decision (Hongwei, 2026-12-12): the rules stay at their evidence levels and the code is tested against their variants |
| The mic gap after a failed voice-pair attempt (DESIGN § Findings) | Recorded 2026-11-29; the test that showed it waits for the kept mic; the fix is ar3's |
| Set-once audio state (DESIGN § Findings, 2026-12-01) | Recorded; the cases are ar2's, the fix (reconciliation) ar3's |
| Findings outside this repository (DESIGN § Findings, handed to their owners) | To hand over with the reshape's review |
