# Audio resilience — phases

<!-- Moved here with the comms modules, 2026-12-06; earlier history is in the repository it came from. Reshaped
2026-12-12 (AR009): the test bed first, reconciliation as the core, the lab and random sequences after. -->

Ordering and checkboxes only. **Status:** [CURRENT_STATE.md](CURRENT_STATE.md). **Spec:** [DESIGN.md](DESIGN.md).

```
ar0 (design) ── ar1 (test bed) ── ar2 (matrix in gtest) ── ar3 (reconciliation + fixes) ── ao (the audio owner, AR015) ── ar4 (lab + random sequences) ── ar5 (device check again)
no device baseline before the build (decided 2026-12-12): the rules' variants are what the code is tested against (AR008)
```

ar1 adds no behaviour: it is what makes each later change show red, then green. ar3 is where the audio path changes,
each change listed in its PR and checked by the matrix. The audio-path freeze from before the move is lifted (Hongwei,
2026-12-12): device and session changes are ordinary work, guarded by ar1's bed and ar2's matrix; the hash guard that
stood for the freeze outside this repository is retired. What neither runs is ar5's (below).

## ar0 — Design (this folder)

- [x] README / DESIGN / DECISIONS (AR001–AR006) / PHASES / CURRENT_STATE (2026-11-20, 2026-12-01)
- [x] Reshape for this repository (2026-12-12): O1 without CallKit the baseline (AR007), our own evidence and every
  variant (AR008), the order (AR009), the scope (AR010); AR006 accepted
- [x] Review of the reshape (#46, merged 2026-12-12)
- [x] Device check list baseline: dropped, not run (Hongwei, 2026-12-12); the rules keep their evidence levels

**Exit:** the reshape merged. The baseline is not run (Hongwei, 2026-12-12).

## ar1 — The test bed (B3, B1, B2, B4)

Behaviour-neutral. Each step lands with the existing tests and golden traces unchanged.

- [x] Fault backend (B3): per kind (mic, speaker, voice pair) × operation (open, read, write, close) × behaviour (fail,
  hang until let go, silence, slow) × from step
- [x] Tone backend and heard read-out (B1): a frequency per participant; per remote stream level, tone present, since,
  in `MediaEngineHealth`; no audio content leaves the process
- [x] Cross-call ledger read-out (B2): `AudioSession`, arbiter, engine retirements — `CrossCallLedger`; the lab
  node's `audio_state` is B5's (ar4)
- [x] gtest helpers: `Hears(rig, a, b, within)` / `BothHear(rig, within)`, `CleanSlate(sources)`,
  `NoHostageDevices(devices, within)` — predicates for `EXPECT_TRUE` that fail with what they read
  (`testing/Expectations.h`)
- [x] OS port (B4): session calls in; interruption / route / reset / app state notifications out; current route and
  settings. iOS steps, each behaviour-neutral: activation and deactivation, then resume and the retry chain's driver,
  then the CallKit-owned path; the AVFoundation port built for iOS in CI
- [x] Android's session logic behind its port (`AndroidAudioSession`); its emulator follows
- [x] Android through the same shape: focus requests and results, losses and gains, communication device asked and in
  effect (from API 31; the speakerphone path before it), the mode, devices added and removed, the microphone
  foreground service (A9) — `EmulatedAndroidPhone` (the host and AudioManager behind `MediaHost`'s ports)
- [x] `AudioIo` (AR011): the session's audio devices out of `MediaEngine`, behaviour-neutral (every existing test and
  golden trace unchanged); `audio_io_test` drives it alone on the fault backend and the emulated phones (the device
  cases of `ios_phone_test` follow it there as the matrix grows; the call rigs keep a few)
- [x] Emulator with R1–R12 and A1–A9, each citing its evidence and with a switch per variant (AR002): iOS
  (`EmulatedIosPhone`, with `PhoneCallRig`: one phone and an Opus far end; heard on the phone = what its speaker
  played) apart from R5 (suspension: the lab's); Android (`EmulatedAndroidPhone`, `android_phone_test` on `AudioIo`
  alone) apart from A5 (the host's own code)

**Exit:** the iOS and Android session logic runs in Linux CI against the emulator; nothing changed on device.

## ar2 — The matrix in gtest

- [x] Fix I1 / I2 times from what the code can promise; write them in DESIGN (3 s and 2 s kept: measured at most
  1.75 s and 10 ms on Linux)
- [x] D1–D5, D8 × M2–M7 × O1 / O2 / O3, under the variants of the rules each case touches, against I1–I5, in-process
  (one engine on an emulated phone and an Opus far end: the session is process-wide); M1 ringing is the calls
  module's (`CallRingtone`); D7 is the lab's
- [x] D6 × M3–M7 × {separate devices, voice pair} with the fault backend, against I3, I4, I5 (I1, I2 logged)
- [x] Bring in draft #9's `media_engine_redial_test` (I4: an ended call's stuck thread): `DeviceFaultRedialTest`, G8
- [x] Each finding of DESIGN § Findings (in this repository) has its case (CURRENT_STATE lists them, red or green)
- [x] Each red case recorded in CURRENT_STATE; the matrix runs in CI with the red cases marked expected (a chosen
  set of 77; the full product is labelled `matrix-full` and run by hand)

**Exit:** the matrix runs in CI; every case is green or a recorded, expected red.

## ar3 — Reconciliation and the fixes (AR006)

- [x] Wanted vs observed per call: the session (active and ours, its settings), the mic's signal (exact-zero frames),
  the route read back (Android through the host: `HostAudioState::output`; iOS: the speaker choice is in the
  category's options, read back with them; adopting a route chosen in the system's UI waits for ar5's phones)
- [x] The reconcile step on the call's tick and on the OS notices that need it (iOS category change); paused while the
  OS holds the audio; under O1 the session reclaimed when the take is over, with or without "ended" (G2)
- [x] Repairs with backoff; a route counts done only when the OS reports it (the next tick reads it back)
- [x] The honest state in `MediaEngineHealth` (`os_has_session`, the reconciliation's report) and the call's hold
  (I2, through `AudioSession::IsInterrupted`); `device.reconcile` metric
- [x] A device call that never returns: the health read never waits on it (G9); an ended call's stuck thread lets
  its devices go (G8; #9's `LetGo` re-evaluated: per lease, not per owner)
- [x] The mic's signal observed (exact zeros for 2 s, a lease without a device) on a device with a mic of its own,
  repaired by the starvation path (G1, G5, G6; G7 where the mode reset silences the mic)
- [x] Under CallKit the session is taken back without CallKit once the take is over (G2, AR007)
- [x] Android: the focus and the mode read back through the host on the call's tick and repaired with backoff; a
  phone call holds a call without the focus (G4, G7, G10); `device.reconcile` metric
- [x] iOS: the session's category, mode and route options read back at a category change and on the call's tick, a
  rewrite undone (G3)
- [x] The dropped speaker tap: a route change a media restart would drop runs in the same call's next session
- [x] The retired session's skipped `Deactivate`: right as it is; the flag it leaves is mended by the reconciliation
- [x] The mic gap after a failed voice-pair attempt: separate devices under the attempt's holds
- [x] The voice-processing open's generation bump: the generation moves when a call's session starts only
- [x] The product-side list handed over (DESIGN § Findings, handed to their owners), with the engine's state each needs

**Exit:** the matrix is green; a device report says what was wanted, observed and repaired.

## ao — The audio owner (AR015)

Before ar4, so ar4's random sequences test the owner's model. Each step lands with the matrix green; ao2's new cases
are red until ao4.

- [x] ao0 — Design: AR015, DESIGN § The audio owner, R14–R17, D9, G15–G18; reviewed; accepted (Hongwei, 2026-12-18)
- [x] ao1 — The target function and its types (claims, facts, target), tested alone over every combination; nothing
  calls it yet (`media/AudioOwnerTarget`: the target, the next step and the mic's health by level)
- [x] ao2 — The emulator: R14–R17 with their variants; D9 in the iOS matrix at M1, M2 and M3 under O1 and O2, each kind
  of the product's notice and "never told"; the
  incident's case (`AnswerInTheAppWhileThePushsSystemCallEnds`), G16's and G17's cases and G18's slow close, recorded
  red
- [x] ao3 — The owner in front of the session, behaviour-neutral: its thread and device worker; `VoipHold`,
  `ActivateShort` and the ring's and clips' calls become claims, one user at a time; the screen's reads take the
  published state; the `AudioSession` functions a product calls stay as thin posts and reads on the owner, deprecated
  by doc comment (removed in a later major), so a pin move needs no change in a product (`media/AudioOwner`; the
  device worker moved to ao4, with the steps that give it work; G18's screen reads green)
- [x] ao4 — The behaviour, each change with its case going green: the ordered steps (ring → call one category
  change) and the device worker that runs their opens and closes, the system call fact and the priority retries, the fallback as a mismatch, the mic's level, the end tone
  behind the close, the outputs from the OS (iOS walks the steps; R18 added; the ring → call repair; G15–G18 and
  D9's `WhileRing` reds green; the speaker choice is the Call claim's output choice, `SetSpeakerphoneOn` and
  `ForgetSpeakerChoice` deprecated by doc comment)
- [x] ao5 — Android and desktop through the same owner (focus and mode as facts and steps); the Android matrix green
  (every platform walks the owner's steps; the paths of before gone from `AudioSessionPlatform`; the owner's priority
  retry timer folded into iOS's retry chain, which stays: DESIGN § What moves; v0.40.0)
- [x] The product's side handed over: the system call notice, the output choice, `mic_silent_ms`, the end tone claim
  and CallKit's delegate queue (DESIGN § Findings, handed to their owners)
- [x] ao6 — Every OS session call on the owner's thread: iOS's resume queue (the notices' follow-ups, the retry chain,
  a busy release's retries, the reconciliation) and Android's focus notices, app-in-front retake and reconciliation run
  on the owner's lane (`AudioOwner::Lane`); a guard counts any session change off that thread and every media test
  fails on it (DESIGN § Threads)

**Exit:** the incident's case and D9 green under every variant; no OS session call outside the owner's thread. Met
(ao6): both hold, the second checked by the guard in every test.

The build (ao1–ao5) is one branch and one draft PR, a commit per step.

## ar4 — Lab OS events and random sequences (B5, B6)

- [x] Lab node: the tone backend and the heard read-out; `audio_state`; the hearing check in the existing call cases
  (a case that passed on counters and fails on hearing is a finding: none did, C1–C17)
- [x] Lab commands: `other_app_audio`, `os_call`, `assistant`, `route`, `media_reset`, `suspend` / `resume` (SIGSTOP /
  SIGCONT), `revoke_mic`, `rewrite_session`
- [x] Cases: the 2026-11-19 sequence (D1 + D5 × M3 → M7, no "ended"), D8 × M3, a redial after each (gtest and the lab:
  C18–C20)
- [x] Generator over the axes and the variants; `--seed` (`PP_AR4_SEED`); replay; minimiser; a failing seed becomes a named case
  (iOS; `media/testing/AudioSequence`)
- [x] Bounded in gtest (4 seeds in CI; the label `ar4-random` for long runs)
- [ ] Nightly in the lab: the lab machine's (CURRENT_STATE § The lab's nightly run)

**Exit:** the 2026-11-19 sequence runs as a lab case with its invariants checked; a nightly run of N sequences.

## ar5 — Device check again

- [ ] The device check list on our Android phone and, when at hand, an iPhone, on a build with ar3's comms version
- [ ] Each rule marked Seen or changed; a changed rule changes the emulator first, then the tests
- [ ] What the bed and the matrix do not run, checked on the phones: the OS ports behind `AudioSessionPlatform`
  (`AudioSession_Ios.mm`, `AndroidPlatform_Android.cpp`), the SDL device backend and `VoiceProcessingIo_Apple`. Until
  then a change to them is listed in its PR and checked on a phone by hand

**Exit:** every rule's evidence recorded; no case depends on an assumption without its variants.

## Promotion

- [ ] CALLS.md: the invariants the call's audio promises (I1–I5), and the honest state a product renders
- [ ] Mark AR decisions superseded by the docs they land in
