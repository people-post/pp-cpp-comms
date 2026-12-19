# Audio resilience — current state

<!-- Moved here with the comms modules, 2026-12-06; earlier history is in the repository it came from. -->

**As of:** 2026-12-18

Design reshaped for this repository (AR007–AR010, AR006 accepted as the core): the session a product owns, without
CallKit, is the baseline; certainty comes from our own tests and phones, never from logs of people's phones; the test
bed comes first, then the matrix, then reconciliation and the fixes. **ar1 done** (v0.23.0): the fault backend (B3),
the hearing check (B1), the session ports and the emulated iPhone and Android phone (B4), the cross-call ledger (B2),
the audio devices out of the engine in `AudioIo` (AR011). **ar2 done** (the matrix): 663 cases on the emulated
phones and the fault backend, each green or a recorded red (below); 77 of them run in CI, the rest by hand
(`ctest -L matrix-full`); three new findings (G8–G10). **ar3 done** (v0.24.0, reconciliation and the fixes): G1–G10
fixed, the engine's honest state (I2) in its health, the route read back on Android, the smaller findings fixed, the
product-side list handed over. **ao0 done** (AR015 accepted, Hongwei, 2026-12-18): one audio owner, from an iPhone's
second call (G15–G18); its build (ao1–ao5) is under way, before ar4 (the lab's OS events and random sequences): **ao1 done** (the owner's pure decisions, nothing calls them yet), **ao2 done** (R14–R17 and D9 in the emulator, the findings' cases recorded red), **ao3 done** (the owner in front of the session, behaviour-neutral; the screen's reads take its published state, G18's reads green), **ao4 done** (the owner's behaviour on iOS: the ordered steps, the system call, the ring → call repair, the fallback as a mismatch, the mic's level, the end tone behind the close; G15–G18 and every D9 red green). No device baseline is
run (Hongwei, 2026-12-12): the rules keep their evidence levels, and their variants are what the code is tested against.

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
| ar2 matrix runner | `media/testing/CallMatrix` (`RunMatrixCase`): a disruption × a moment × an owner, I1–I5 measured, one `MATRIX` line per case; a control case (`Nothing`) at every moment (DESIGN § The matrix) |
| ar2 iOS matrix | `ios_matrix_test`: D1–D5, D8 × M2–M7 × O1 / O2 under R2, R4, R6, R7, R10, R11 variants (270 cases; 33 in CI) |
| ar2 Android matrix | `android_matrix_test`: D1, D3, D5, D8 × M2–M7 under A1–A4, A6–A9 variants, O3 (162 cases; 23 in CI) |
| ar2 fault matrix | `device_fault_matrix_test`: D6 × M3–M7 × {separate, voice pair}, I3–I5 asserted, I1–I2 logged (230 cases; 20 in CI); `DeviceFaultRedialTest` (draft #9's case, G8) |
| ar2 sets | CI runs 86 chosen cases (`kCi`, about 35 s; 9 of them D9's since ao2); the other 697 carry the ctest label `matrix-full` (`ctest -L matrix-full`), left out of CI (`-LE matrix-full`) |
| ar3 stuck device calls (G8, G9) | A device call that never returns holds nothing else: the health read never waits on a lease (`AudioLeaseHandle`), and a stopping session stuck for 1 s lets its devices go; the G9 reds and the G8 skip are gone |
| ar3 a mic that gives nothing (G1, G5, G6; G7 in part) | On a device with a mic of its own (`AudioSession::HasOwnMic`), exact zeros for 2 s and a lease without a device take the starvation path (reopen, rebuild, `capture_lost`); the G1, G5 and G6 reds and the phone tests' skips are gone |
| ar3 Android reconciliation (G4, G7, G10) | `AudioSession::Reconcile` on the call's tick (every second while capturing) reads the phone's audio state through the host (`MediaHost::read_audio_state`): a lost focus asked for again once no other app plays, a reset mode set again, a phone call holds the call even without the focus; `ReconcileMismatch` (backoff 1 s → 30 s, `reconcile` log line, `device.reconcile` metric); the G4 and G10 reds are gone |
| ar3 the dropped speaker tap | A route change a retired session had not run runs in the same call's next session (`MediaEngine::RunCarriedRoute`); another call's is dropped |
| ar3 the Android route read back | The host reports where the call is heard; a speaker or earpiece that is not the call's choice is pushed again around the devices; a headset is never fought |
| ar3 honest state (I2) | `MediaEngineHealth::os_has_session` and the reconciliation's report (`reconcile_device`, `reconcile_observed`, `reconcile_ms`: a mismatch still there after 3 repairs or 10 s); the hold follows `AudioSession::IsInterrupted` |
| ar3 iOS session rewrite (G3) | The port reads the session's settings back (`IosAudioSessionPort::ReadSettings`); a rewrite by someone else in the process is undone at its notice or the reconcile tick; `ios_phone_test` has no skip left |
| ar3 CallKit not relied on (G2) | An interruption ends CallKit's activation; the retry chain takes the session back itself once the take is over (the app in front, no other audio); reopens later in the call do not wait for CallKit |
| ar1 audio I/O (AR011) | `media/AudioIo` owns the devices, `MediaEngine` the data flow; behaviour-neutral move; `audio_io_test` (16 cases: devices, voice pair and its fallback, no mic, starvation, reopen, route change, an iPhone call's take) |
| ao1 the owner's decisions (AR015) | `media/AudioOwnerTarget`, pure: `DecideAudioTarget` (claims × facts → the session's settings, the devices, the output, the claim that plays, or a wait with its reason; DESIGN's table), `NextStep` (close dropped streams → category → activate → devices → output; deactivate last) and `JudgeMicHealth` (silent reported always, repaired only when attributable; R17); `audio_owner_target_test` (18 cases); nothing calls them yet |
| ao2 the emulator's new rules (AR015) | `EmulatedIosPhone`: R14 (`priority`, `system_call_disturbs_active`; a system call reported and ended, `SystemCallReported` / `SystemCallEnded`, of the three kinds), R15 (`route_mic`; `StreamDeath::NearSilence`), R16 (`reads_wait_for_set_active`, `deactivate_delay`), R17 (`external_input_gates`; `FaultScript::SetInputGate`); M1 in the matrix runner (the ring's session, the answer in the app) |
| ao2 D9 in the iOS matrix | `ios_matrix_test`: D9 at M1–M3 × O1 / O2, two shapes (ends at once; shown and pending) × told / never told (the notice has no receiver until ao4) × R14's variants (120 cases; 9 in CI). Red until ao4: `SystemCall*_WhileRing_Ringing` I1 (4, O1): the ring's mixable activation was never let go before the call's (G15); the told cases reach the owner since ao4 |
| ao2 the findings' cases | `ios_owner_cases_test` (15 cases, in CI). Recorded red: `AnswerInTheAppWhileThePushsSystemCallEnds` heard 1.1 s after the answer, not within 1 s (G15), and not on the voice pair at the end (G16); `IosVoicePairReturnTest` under each R14 variant: the voice pair not back (G16); `IosSpeakerTapSeparateTest` after a route change the engine does not make: exact zeros reopened after 2 s but not reported, near-silence neither reported nor repaired (G17; the tap itself is covered by the engine's reopen); `IosSlowReleaseTest/ReadsWait`: the screen's route read waits 1.1 s (G18, I5). Green: the end tone after the slow release (G18's loss not reproduced), a second push during a live call (taken or not), a headset's gate (R17: no reopen, no chop; its report is ao4's) |
| ao3 the owner in front of the session (AR015) | `media/AudioOwner`: one per process, its own serial thread; `Post` returns a `Claim` at once, dropping it takes the claim back; each step and each notice (`NoteChanged`: the iOS notices, a route applied, a release tried, the interruption marks, CallKit's activation, the reconcile) publishes `Published` (claims, output, route line, speaker choice, toggle), read under a lock held only for the pointer. `AudioIo` and the ringback post Call / Ringback claims, the ring a Ring claim; `VoipHold`, `ReapplyVoip`, the ring's and the clips' functions are claims with a wait (deprecated by doc comment); `CurrentOutput`, `RouteStateForLog`, `IsSpeakerphoneOn`, `SupportsSpeakerToggle` read the published state. Behaviour-neutral: claims are served through today's session paths in today's order; `SetSpeakerphoneOn`, `SetSystemManaged` / `NotifySystemActivation`, `CancelPendingDeactivate`, the retry chain and the reconcile stay on their threads (ao4). G18's screen reads: 0 ms under R16 (was 1.1 s); every other recorded red unchanged. `audio_owner_test` (9 cases) |
| ao4 R18 and G18's end tone (AR015) | `EmulatedIosPhone`: R18 (`release_busy`: an open during the release is refused or waits). R18 runs in 2 cases (`IosSlowReleaseTest/ReadsWait_OpensRefused`, `_OpensDelayed`), none of the matrix's. `IosSlowReleaseTest` hangs up on a thread of its own and starts the end tone once the call's devices closed, as on the phone: red before the owner's end tone claim under each variant (lost under R18's refusal, 1.3 s late otherwise), green since (below) |
| ao4 the owner's behaviour (AR015) | iOS takes the owner's steps (`AudioSessionPlatform::TakesSteps`): the walk from `DecideAudioTarget` / `NextStep` (the dropped streams, the category, the activation, the fallback's device ask, the output; the deactivation last); ring → call is one category change and an activation, no release. The system call fact (`NoteSystemCall` / `NoteSystemCallEnded`; a call reported to end at once bounded to 3 s): a Call claim not served waits on hold (I2); what runs is left alone. A refusal for priority is retried at 100 ms doubling to 800 ms for 5 s, our own ring's activation still standing let go at once once no system call is up (AR015's point 4, amended). The device worker asks the call for the voice pair again while it reports separate devices on a device with a unit (2 s doubling to 60 s; `MediaDeviceArbiter::HasVoiceUnit`). The mic's level per packet (`JudgeMicHealth`): `mic_silent_ms` in the engine's health, the owner's published state and the call's summary line; near-silence repaired when attributable. The End tone claim keeps the session (dropped after 1.5 s if the call's devices never close). `SetSpeakerphoneOn` / `ForgetSpeakerChoice` post the Call claim's output choice (`AudioOwner::SetOutputChoice`; deprecated by doc comment), applied when the device has that output. Green: G15 (heard about 0.4–0.5 s after the answer), G16 (the voice pair back under every R14 variant), G17 (near-silence repaired; the cases now read R15's silencing as a state), G18 (the end tone heard about 160 ms after its start under every R16 × R18 variant), D9's 4 `WhileRing` reds; `kKnownReds` empty in both tests. Android and the desktop keep the paths of before (ao5). `audio_owner_test` 18 cases (9 new) |
| After ar3: iPhone calls (2026-12-16) | Found on a device, reproduced on the emulated phone: voice processing's exact zeros reopened a working mic every 2 s, chopping the call (AR012, v0.34.2); the live session was one flag every user cleared, so a late release silenced a redial's ringback or left a call on the earpiece whatever Speaker said (G11; AR013, v0.35.0: holds). The ringback plays at -6 dBFS; `AudioSession::CurrentOutput` says where the call is heard, for the screen to show beside the choice. A glitch every 30 s (G12): the session step checks only what the call needs and leaves what three repairs did not change (AR014, v0.35.1); the phone's log is still to confirm the cause. A call under CallKit whose session another app took before its audio started had a dead mic (G13, v0.35.2). A Speaker tap that did not take (G14, v0.37.1): with Speaker chosen and the call on the earpiece the override is cleared before it is set again, in case iOS still counts it as set after CallKit's late activation (R13, assumed) |

## Related work

| Item | State |
|------|-------|
| Draft #9: an ended call's stuck audio thread no longer keeps the mic (`MediaDeviceArbiter::LetGo` at the slow-join warning), with `media_engine_redial_test` and two arbiter tests | Draft; its test is in the matrix (`DeviceFaultRedialTest`, G8); ar3 fixes G8 per lease instead (`AudioLeaseHandle::LetGo`), so the draft can close |
| The audio-path freeze from before the move | Lifted (Hongwei, 2026-12-12); the hash guard outside this repository is retired. ar1's bed and ar2's matrix guard the audio path; the OS ports, the SDL backend and `VoiceProcessingIo_Apple` are ar5's (PHASES) |
| Device check list baseline (ar0) | Not run, by decision (Hongwei, 2026-12-12): the rules stay at their evidence levels and the code is tested against their variants |
| The mic gap after a failed voice-pair attempt (DESIGN § Findings) | Fixed in ar3: without the unit the arbiter opens separate devices under the attempt's holds |
| Set-once audio state (DESIGN § Findings, 2026-12-01) | The mode, the focus and the route reconciled on Android (ar3). The mode on a speaker-only device is normal, the call's own, and is left alone (after ar3: before, the tick set communication there each time) |
| SDL's session rewrites on iOS (R10; DESIGN § Findings) | Taken out after ar3: pp-cpp-sdl v1.1.0's hint is set, so SDL leaves the session to `AudioSession`; the incoming ring takes it through `AudioSession::ActivateForRing`, the ringback as before. A phone check of a ring during a call, with the hint, is ar5's |
| Findings outside this repository (DESIGN § Findings, handed to their owners) | Handed over 2026-12-12 with ar3: the product's list (the Android read-back port, the honest state on screens, the earlier items) and SDL's |

## The matrix's reds (ar2)

Each red was a finding's (DESIGN § Findings), listed in its test's `kKnownReds`: run and printed, not asserted,
until ar3 fixed it. Every one is fixed (G1, G2, G4–G6, G8–G10 had reds; the lists are empty), so the whole matrix is a
gate again; a new red goes back into its test's list with its finding.

Logged by the fault matrix, not asserted there (a device that fails for good is not the engine's to bring back): I1
after an open that failed or gave silence at M4 and M7 (G6 and G5 on the fault backend), and I2 for every read or
write fault at M3 and M4 (nothing in the engine's health says a mic or speaker has stopped working: the
digital-silence finding).

Findings with no red in the matrix: G3 and G7 (`ios_phone_test` and `android_phone_test` show them; in the matrix a
rewrite or a mode reset keeps the running call's audio for the window measured; both fixed in ar3), an "ended" that never comes under
O1 (R2, R11: every variant recovered), the voice-processing open's generation bump (fixed in ar3: a queued interruption was dropped), the retired session's skipped
`Deactivate` (I3 held everywhere; the flag it leaves is mended by the reconciliation, ar3), the mic gap after a failed voice-pair attempt (needs two sessions starting at once; fixed in ar3),
the R12 speaker override (not reproduced on iOS; the Android route is read back since ar3), the dropped speaker tap (fixed in ar3,
`DeviceFaultRouteTest`), the ringtone during
a call (the calls module's, M1).

