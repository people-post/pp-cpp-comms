# Audio resilience — design

<!-- Moved here with the comms modules, 2026-12-06; earlier history is in the repository it came from. Reshaped
2026-12-12 for this repository: the session a product owns is the baseline, reconciliation is the core, certainty comes
from our own tests and phones (AR007–AR010). -->

**Phase status:** [CURRENT_STATE.md](CURRENT_STATE.md) only. **Order:** [PHASES.md](PHASES.md). **Rationale:** [DECISIONS.md](DECISIONS.md).

## Overview

A call's audio passes through three things this repository does not control: the phone's audio system (iOS's audio
session, Android's audio focus and routes), the audio hardware behind it, and the lifecycle of the product it runs in
(inactive, background, suspended). Each can take the audio away, give it back without saying so, refuse it, rewrite it,
or stall a thread that is using it. This project makes the engine correct for that whole class, not one incident
([AR001](DECISIONS.md#ar001--test-the-class-not-the-incident)), with no help from outside it: no CallKit
([AR007](DECISIONS.md#ar007--the-session-a-product-owns-is-the-baseline-callkit-is-never-relied-on)) and no logs from
people's phones ([AR008](DECISIONS.md#ar008--certainty-from-our-own-tests-never-from-logs-of-peoples-phones)).

1. **Measure hearing** — a known tone goes in on one side and is detected on the other, so a test can tell "the other
   side hears me" from "packets flow" ([AR003](DECISIONS.md#ar003--hearing-is-measured-not-inferred-from-packets)).
2. **State the invariants** that must hold whatever happens (§ [Invariants](#invariants)).
3. **Play the OS and the hardware** in tests: a fault-injecting device backend, and an emulator of the phone's audio
   system behind a port in `AudioSession`, running every variant of what the OS might do
   ([AR002](DECISIONS.md#ar002--the-emulator-is-a-model-of-the-os-every-rule-with-its-evidence)).
4. **Reconcile** — a call compares what it wants of its devices with what it observes, and repairs the difference
   (§ [Device reconciliation](#device-reconciliation-ar006)). This is how a call recovers when nothing outside it helps.
5. **Cross the matrix** — disruptions × moments × who owns the session — in written cases and seeded random sequences,
   checking the invariants after every step.

## Goals

- Every invariant holds for a session the product owns without CallKit (O1), checked in gtest for every row of the
  matrix the emulator can host, and in this repository's lab where two real stacks are needed.
- The iOS and Android session logic (`AudioSession_Ios.mm`, `AudioSession_Android.cpp`) runs in tests on Linux.
- Where the OS's behaviour is not documented and not seen on our phones, the code is correct under each variant, and a
  test shows it.
- A failure found by the random sequences becomes a named case and, where it can, a gtest.
- What only a real phone can show is a short, written device check list (§ [Device check list](#device-check-list)),
  run by us on our phones.

## Non-goals

- Audio quality (MOS, echo, loudness, latency budgets): this project asks "is it heard", not "how well".
- Automating real phones.
- A product's own parts: its ringtone, its platform glue for routes and focus, its call screens, whether it adopts
  CallKit ([AR010](DECISIONS.md#ar010--the-scope-follows-the-repositories)). Findings there are handed to their owners
  (§ [Findings](#findings)); the engine is made to survive them.
- SDL's audio backend, which pp-cpp-sdl owns. Its findings are handed there; the engine survives its session rewrites.
- Video and the camera (the camera has budgets already, L016; the matrix can take it later).

## Coverage today

Inventory 2026-11-20, re-checked on main 2026-12-12.

**Network and signalling: covered.** Call and live-session cases run in gtest over the in-process sims, and this
repository's lab (`tools/lab`, Docker) runs real lab nodes over the mesh and a serving node: calls, group calls, live
sessions, restarts, version mixes. The lab nodes have no audio devices: the engine sends silence every 40 ms (V067),
and the lab counts frames.

**Audio: covered as isolated rules.** Unit tests in `modules/media/tests/`:

| Area | Tests |
|------|-------|
| The interruption flag and its end handlers | `audio_session_interruption_test` (8): the flag, handlers per engine, silence while interrupted, a reopen waits for the end, voice processing tried again |
| iOS retry rules | `resume_retry_chain_test` (16): the chain's ticks and results — pure, no session |
| Android audio focus | `audio_focus_interruption_test` (7) |
| Android route changes, SDL rebuilds | `audio_route_recovery_test` (17), `audio_reset_handoff_test` (6) |
| A starved mic | `capture_starve_policy_test` (4) |
| A frame every packet length | `media_engine_liveness_test` (6) |
| Device budgets | `media_device_arbiter_test` (40) incl. `StuckDeviceTest` (opens / closes past their budget) |

### The four gaps

1. **Nothing checks that the other side hears.** Every engine in a test or a lab node sends silence, and
   `rx_audio_frames` counts silent packets too. Every case passes while packets flow; "I can't hear you" is the one
   thing nothing checks.
2. **The phone's audio system is never in a test.** `AudioSession_Ios.mm` builds only for iOS and has no test; on Linux
   `AudioSession` is empty stubs (`AudioSession_Default.cpp`). Nothing can say "another app took the audio", "a phone
   call came in", "the take ended without telling us", "the headset went away" or "media services reset".
3. **Nothing checks what one call leaves behind for the next.** Process-wide state can survive a hang-up
   (§ [Cross-call state](#cross-call-state)). One unit test touches any of it (`ClearInterruption` at a call's end).
4. **Device faults are covered for their budgets, not their side effects.** An open or close past its budget is
   covered; a read or write that blocks, a mic that gives silence, an open refused in the background, are not — and
   those leave media threads stuck, which is where side effects come from.

## The model

Three axes. A test case is one point of their product, or a sequence of points.

### Disruptions

| Id | Disruption | Platforms |
|----|------------|-----------|
| D1 | The OS takes the audio: another app's media (non-mixable), a phone call, another app's call, a voice assistant, an alarm | iOS (interruption), Android (focus loss: transient, for good) |
| D2 | The take ends: with an "ended", without one (Siri; iOS 17+ `route_disconnected`), while in the background, or never | iOS, Android |
| D3 | A route change: Bluetooth or wired comes / goes, the speaker toggled, a car | iOS, Android |
| D4 | Media services reset (iOS `AVAudioSessionMediaServicesWereReset`) | iOS |
| D5 | Lifecycle: inactive (Control Center, a banner, Face ID), background, suspended, killed and relaunched | iOS, Android |
| D6 | Device faults: an open fails, an open hangs, a read / write blocks, a close hangs, a device gives silence | all |
| D7 | The mic permission revoked mid-call (Android kills the process: D7 there is a process death mid-call) | iOS, Android |
| D8 | Someone else in the process rewrites the session: SDL opening or closing a stream (R10), a ringtone over a live call (`CallRingtone`) | iOS, Android (mode) |

### Moments

M1 ringing (in or out) · M2 connecting · M3 in the call · M4 during a device reopen · M5 during the hang-up · M6
between calls · M7 at a redial.

### Who owns the session

| Id | Owner | Status |
|----|-------|--------|
| **O1** | The product: it activates the session through the engine (iOS without CallKit; desktop) | **The baseline** ([AR007](DECISIONS.md#ar007--the-session-a-product-owns-is-the-baseline-callkit-is-never-relied-on)): every invariant must hold |
| O2 | CallKit: the system activates the session and tells the engine | Supported, tested; no invariant depends on it |
| O3 | Android audio focus: the engine asks, the OS grants or refuses | Observed, never assumed granted |

Under O1 nothing outside the engine will say the audio can come back when the OS does not (R2), so the engine finds out
itself: it observes the session (§ [Device reconciliation](#device-reconciliation-ar006)) and reclaims it when the take
is over, with or without an "ended".

### Invariants

Checked after every step of a case or sequence. The times are fixed (ar2) from the matrix's measurements on Linux
(Release, 2026-12-12): where a case recovers, both sides hear again within 1.75 s of the disruption's end (median
0.34 s, the hearing check's own delay included); where the engine says so at all, it says so within 10 ms. The budgets
keep the margin for slower machines (the CI runners, phones).

| Id | Invariant | Measured by |
|----|-----------|-------------|
| **I1 Recovery** | Once a disruption is over (the take ended, said or not; the product active again and nothing else holds the audio), both sides hear each other again within **3 s** | The hearing check (B1), both directions |
| **I2 Honesty** | While a side cannot send or play audio, the engine's state says so, and why, within **2 s**, and the call tells the other side (on hold); there is no silent dead call. How a product shows it is the product's | `MediaEngineHealth` (interrupted, mic missing, the reconciliation's state) and the call's `on_hold` / `media_status` vs the hearing check |
| **I3 Clean slate** | After a hang-up, the next call behaves as the first call after start: the same devices, voice processing, no interruption or hold carried over | The cross-call state ledger (B2) compared with a fresh process |
| **I4 No hostage devices** | A call that has ended holds no device past a bounded time (today 2 s, `kJoinStageWarnAfter`) | `MediaDeviceArbiter::Holders` |
| **I5 Control never blocks** | Hang-up, redial, answer and the engine's calls from the UI thread return within their budgets (**500 ms** in the matrix) whatever the hardware does (L016) | Call round-trip times in tests and lab nodes (the matrix: start, hang-up and the health read); the owner threads' watchdogs |

The 2026-11-19 incident broke I1, I2, I3 and I4 at once.

### Cross-call state

What can outlive a call today (I3's ledger, `media/testing/CrossCallLedger`: each entry read as the ledger's field).

| State | Where | Ledger |
|-------|-------|--------|
| The interruption flag | `AudioSessionInterruptions.cpp` `g_interrupted` | `interrupted` |
| Session in use, voice in use, voice playback | `IosAudioSession` `session_active_`, `voice_active_`, `voice_playback_`; `AndroidAudioSession` `session_active_` | `ios.*`, `android.session_active` |
| CallKit owns the session / CallKit activated it | `IosAudioSession` `system_managed_`, `system_active_` | `ios.system_managed`, `ios.system_active` |
| The retry chain | `IosAudioSession` `chain_` (read on its resume queue) | `ios.retry_chain` |
| The focus lost for good (Android) | `AndroidAudioSession` `focus_` | `android.focus_lost_for_good` |
| The speaker choice | `IosAudioSession` / `AndroidAudioSession` `speakerphone_` | `ios.speakerphone`, `android.speakerphone` |
| Who holds the live session | `AudioSessionPlatform.cpp` (`AudioSession::VoipHold`, AR013) | `voip_held` |
| Open mic endpoints | `MicEndpoints.cpp` | `mic_endpoint_open` |
| Who holds which device; device threads stuck | `MediaDeviceArbiter` holders, lanes | `*_holders`, `stuck` |
| Retired sessions still cleaning up | `MediaEngine` `retirements_` | `retirements_running` |
| The session generation | `IosAudioSession` `session_gen_` | not read: a counter |
| The last route change | `AudioSessionInterruptions.cpp` `g_route_changed_ms` | not read: a time its readers judge by age |
| The route Android last pushed | `AndroidAudioSession` `routed_` | not read: only while the session stays active, which `android.session_active` shows |
| A stuck rebuild (Android) | `SdlAudioReset` `SdlAudioResetSupported` turning false | not read: the SDL backend's, outside the gtests |
| SDL's own idea of the iOS session (outside; observed only) | pp-cpp-sdl `SDL_coreaudio.m` `session_active` (§ [Findings](#findings)) | not read |

## Building blocks

| Id | Block | Where it runs | Needs the `AudioSession` split? |
|----|-------|---------------|------|
| B1 | Hearing check | gtest + lab nodes | No |
| B2 | Cross-call state ledger | gtest + lab nodes | No |
| B3 | Fault-injecting device backend | gtest (+ lab nodes through a backend option) | No |
| B4 | Platform audio emulator (iOS and Android) | gtest + lab nodes | **Yes** |
| B5 | Lab commands for OS events | lab nodes | Partly (B4 for D1–D4, D8) |
| B6 | Seeded random sequences | gtest (bounded), lab (nightly) | Best with B4 |

### B1 — Hearing check

- **Signal in:** a device backend whose mic plays a known tone (one frequency per participant, so a group call can tell
  who is heard), the audio counterpart of `SyntheticVideo`. gtests use it as a backend; the lab node takes it with an
  option.
- **Heard out:** per remote stream, the decoded level and whether the sender's tone is present (a Goertzel filter at its
  frequency, cheap and certain), over a short window. Exposed in `MediaEngineHealth` and in the lab node's `state`
  (`heard: {identity: {level, tone, since_ms}}`).
- **Never content:** the check reads levels and one frequency's energy; nothing of the audio leaves the process.
- Mute, hold and silence frames read as "not heard", which is what I2 compares against.

### B2 — Cross-call state ledger

- `media/testing/CrossCallLedger`: a test-only read-out of every entry in § [Cross-call state](#cross-call-state)
  (the sessions' `StateForTest()`, `MediaDeviceArbiter::Health`, the engine's retirements), from the sources a test
  has (an arbiter, an engine, an emulated phone). The lab node command `audio_state` is B5's (ar4).
- I3 check: after any hang-up, once retirements are done (bounded), the ledger equals a fresh process's
  (`WaitForFreshLedger`; a difference prints as the entries that differ).

### B3 — Fault-injecting device backend

- `media/testing/FaultDeviceBackend` (`pp_media_testing`): an `IMediaDeviceBackend` whose devices work like real ones
  — a mic that gives a quiet room's signal at its rate (never exact zeros), a speaker that drains at its rate and
  counts what it played — until the test's `FaultScript` injects a fault: per device (mic, speaker, voice pair) and
  operation (open, read, write, close), **fail**, **hang until removed**, **give silence**, **slow by N ms**, after a
  number of calls let through. The script counts calls, held calls and open devices (I4's read-out); the mic's signal
  can be set (B1's tone). With or without a voice-processing unit.
- Draft #9's `media_engine_redial_test.cpp` (the mic read wedged during an interruption; the redial refused the mic,
  I4) is on it: `DeviceFaultRedialTest` in `device_fault_matrix_test.cpp` (G8).
- The matrix in gtest: D6 × M3–M7 × the separate-devices and voice-pair paths, each checked against I3, I4, I5.

### B4 — Platform audio emulator

The seam ([AR004](DECISIONS.md#ar004--split-audiosession-into-a-portable-core-and-an-os-port)): `AudioSession_Ios.mm`
splits into

- a **portable core** — the session's state, activation, resume and retry, the CallKit-owned path, voice clips,
  deactivation with its busy retries — in C++, built everywhere; and
- an **OS port** — `setCategory` / `setMode` / `setActive` / `overrideOutputAudioPort`, the notifications in
  (interruption began / ended with reason, route change, media services reset, app state, protected data), the current
  route and session settings — implemented once on AVFoundation (iOS) and once by the emulator.

`ResumeRetryChain` is already split this way. Android's `AudioSession_Android.cpp` / `AudioFocusInterruption` gets the
same shape: focus requests and their results, losses and gains, the communication device asked and the one in effect,
the audio mode, devices added and removed.

The emulator is a scriptable model of the phone's audio system: who holds the audio (us, "another app", a phone call),
what `setActive` or a focus request answers given the product's state, which notifications it sends and when, what our
endpoints do meanwhile (the fault backend, B3, follows the emulator: an interrupted session's units give nothing), and
someone else in the process rewriting the session (D8). Each rule has a switch for each of its variants
(§ [The emulator's rules](#the-emulators-rules-and-their-evidence)); the matrix runs under all of them.

The split lands in small steps, each behaviour-neutral and run under B1 and B3 before the next (activation first, then
resume, then the CallKit path, then Android).

### B5 — Lab commands for OS events

Lab node commands that drive the emulator and the lifecycle:

| Command | Plays |
|---------|-------|
| `other_app_audio start\|stop [mixable] [no_end]` | another app's media in front (D1, D2) |
| `os_call start\|end` | a phone call over ours (D1) |
| `assistant start\|end` | a take with no "ended" (D2) |
| `route bt_on\|bt_off\|wired_on\|wired_off\|speaker` | D3 |
| `media_reset` | D4 |
| `inactive` / `background` / `foreground` / `suspend` / `resume` | D5; `suspend` is `SIGSTOP` of the node, `resume` `SIGCONT` (a suspended process runs nothing, its sockets age) |
| `revoke_mic` | D7 (on Android: the node killed mid-call) |
| `rewrite_session playback\|speaker` | D8 |
| `audio_state` | B2's ledger |

### B6 — Seeded random sequences

- A generator draws steps from the three axes and the rules' variants (weighted: D1–D2, D5 and D8 most), runs them
  against two or three participants in a call, and checks I1–I5 after every step with its time budget.
- The seed is printed and replayable (`--seed`); a failing seed is minimised (drop steps while it still fails) and
  committed as a named case.
- Bounded in gtest (a few hundred steps, in-process, B3 + B4); nightly in the lab.

## The emulator's rules and their evidence

The emulator plays a **model**; a test that passes against it shows our code handles the model
([AR002](DECISIONS.md#ar002--the-emulator-is-a-model-of-the-os-every-rule-with-its-evidence)). So every rule carries its
evidence, and an observation on our phone that disagrees changes the rule first, then the tests.

Evidence levels: **Doc** (Apple / Android documentation); **Seen** (one of our own phones showed it in a run of the
device check list, with the date); **Assumed** (believed, or seen only in reports before this repository: not yet seen
by us). For a rule that is not Doc or Seen, the **variants** column lists what else the OS might do: the code must hold
the invariants under each, and the emulator runs each.

| # | Rule (iOS) | Evidence | Variants the code must survive |
|---|------------|----------|-------------------------------|
| R1 | A foreground app activating a non-mixable session interrupts an O1 PlayAndRecord session: "began" is sent and our units stop | Doc | — |
| R2 | "Ended" is not guaranteed (Siri sends none; iOS 17+ `route_disconnected` sends none) | Doc | "ended" comes; comes late; never comes; comes without `shouldResume` |
| R3 | A background app activating a non-mixable session fails (`CannotInterruptOthers`) | Doc | — |
| R4 | An app in the background cannot start recording (a unit start or a mic open fails) | Assumed | the open fails; it succeeds and gives silence; it succeeds |
| R5 | An app with the `audio` background mode is suspended soon after it stops playing and recording; a suspended app runs no timers or threads | Doc / Assumed (timing) | suspended at once; after seconds; not at all |
| R6 | A CallKit-owned (O2) session has phone-call priority: another app's media does not interrupt it | Assumed | it is not interrupted; it is (the engine then treats it as O1) |
| R7 | After a non-call interruption of a CallKit session, CallKit does not send `didActivateAudioSession` again | Assumed | it sends it; it never does (the engine reclaims the session itself) |
| R8 | Media services reset drops every session setting; the app must set them again | Doc | — |
| R9 | `setActive:NO` while a voice-processing unit runs fails `IsBusy` | Assumed (an earlier device log) | it fails; it succeeds |
| R10 | Opening or closing an SDL device rewrites the session's category and options (`DefaultToSpeaker`, `DuckOthers`, …) and toggles `setActive` | Assumed (read in pp-cpp-sdl's `SDL_coreaudio.m` `UpdateAudioSession`; not yet seen) | rewritten to Playback (no input); to PlayAndRecord + DefaultToSpeaker; deactivated |
| R11 | Coming back to the foreground after an interruption, the app gets no notice unless it asks (`DidBecomeActive` only) | Assumed | "ended" arrives on return; nothing arrives; the session is silently ours again |
| R12 | `overrideOutputAudioPort` lasts until the next route change | Doc | — |
| R13 | CallKit's activation that comes after the call activated the session itself (its `didActivateAudioSession` later than the call's wait) puts the call on the earpiece, whatever "default to speaker" says | Assumed (an iPhone's Speaker tap that did not take, mostly after an earlier call, 2026-12-17; no log) | the route is kept; the call goes to the earpiece and the override goes; it goes to the earpiece and iOS still counts the speaker override as set, so the same override again changes nothing |

| # | Rule (Android) | Evidence | Variants the code must survive |
|---|----------------|----------|-------------------------------|
| A1 | Another app's media or a phone call takes focus: a transient loss, then a gain when it ends | Doc | the gain comes; never comes; comes while in the background |
| A2 | A loss for good is not followed by a gain | Doc | — |
| A3 | The focus request may be refused or delayed | Doc | granted; delayed; refused |
| A4 | A route change disconnects an open recording stream, and SDL's AAudio default device may die with it | Assumed (earlier device reports; `SdlAudioReset.h`) | the stream survives; it errors; it gives zeros |
| A5 | The route API depends on the API level (minimum 24): from API 31 `setCommunicationDevice` / `getCommunicationDevice`, which may find no device or fail, and the device in effect can differ from the one asked; before 31 `setSpeakerphoneOn` / `isSpeakerphoneOn` (and SCO for Bluetooth) | Doc | — (both paths are tested) |
| A6 | Another app's `setMode`, or the OS, can reset our audio mode | Assumed | the mode stays; it is reset |
| A7 | Re-pushing an unchanged route kills an AAudio capture on some phones | Assumed (an earlier device report, on the Moto we test with) | it does; it does not |
| A8 | `AudioRecord` can feed exact zeros after a speaker or mode change until reopened | Assumed (comment in `StartCaptureLoop`) | it does; it does not |
| A9 | Capture in the background needs a microphone foreground service started while in the foreground (API 28: background apps get no mic input; 30+: while-in-use permission; 34+: the service's `microphone` type declared); without it the mic gives zeros or fails | Doc | zeros; an error; the service refused to start |

## The audio I/O (AR011)

`media/AudioIo`: a session's audio devices, apart from its data flow. The engine creates one per media session and
talks to it only through this interface.

**Owns:** the mic and speaker leases (the voice-processing pair or separate devices, the fallback between them, the
pair disabled for the call after repeated starvation); the OS session's activation and its release at the end (with the
process-wide generation that keeps a retired session from undoing a newer one); opening, reopening and rebuilding the
devices (starvation, a reopen asked for, the devices free again, the audio rebuild); route changes (the mic closed
first where the platform needs it); the reaction to the OS taking and returning the audio; the mic handover from the
session before; in ar3, reconciliation (AR006). Its threads: **io** (opens, reopens, reads the mic) and **playout**
(the device clock, writes the speaker).

**Gives the call** (on the io thread) captured packets of 40 ms: the mic's PCM with how much is still queued (its first
sample's time), or paced silence and why (no device, starved); with each, whether the OS holds the session and whether
the voice unit captured it. The call mutes, suppresses noise (not after the voice unit), encodes and sends; with the OS
holding the session it sends silence whatever the packet holds.

**Takes from the call** (on the playout thread): the next 20 ms frames to play, mixed by the call, which applies the
voice unit's gain when `AudioIo` says the voice unit plays them; `AudioIo` writes them. The device's queue decides how
many frames a tick takes (at most three).

**Reports:** capture available, opening or reopening, capture lost, whether the mic is open, the voice unit's
underruns, the route change state — the parts of `MediaEngineHealth` and `IMediaView` that are about devices. Whether
the mic is wanted, and how long it has been missing, stay with the call.

**Asked by the engine:** start (the session's spec and holder), stop, join (with the slow-join watch), release;
reopen (the interruption's end, SoftMigrate, a speaker tap's reopen); a route change to run around the devices.

**Lock order:** the engine's media lock comes before `AudioIo`'s: the engine may call `AudioIo` under its media lock,
and `AudioIo` never calls the engine while holding its own lock. A frame crosses with no `AudioIo` lock held.

**Tests:** `audio_io_test` drives it alone against the fault backend (B3) and the emulated phones (B4): the matrix's
home. The engine's data flow is tested with PCM in and out. The call rigs (`AudioCallRig`, `PhoneCallRig`) are the
integration check: a few cases per platform, not the matrix.

## Device reconciliation (AR006)

Accepted 2026-12-12 as the core. A call keeps what it wants of its devices apart from what it observes, and closes the
gap.

**Wanted** (the call owns it; only the person or the call's own logic changes it):

| Device | Wanted | Changed by |
|--------|--------|-----------|
| Session | active and ours, with the call's settings (category, mode, options; Android mode and focus) | the call's start and end |
| Mic | recording, unless muted | mute, the call's start and end |
| Output route | the person's choice (earpiece or speaker), or the headset / Bluetooth device when one is connected | the speaker tap, a device connecting or going, the system's own UI (taken as the person's new choice, not reverted) |

Camera and video sent keep their current mechanisms (the waiting camera, L016; the adaptation re-judges every tick);
they join the table when video joins the matrix.

**Observed** (by effect, never by the flag we set):

| Device | Observed as | Today |
|--------|-------------|-------|
| Session | iOS: whether the session is active and the other audio is not playing (`secondaryAudioShouldBeSilencedHint`, `isOtherAudioPlaying`), its category and the output against the speaker choice (AR014: not the mode or the Bluetooth bit). Android: the audio mode and whether we hold focus | our own flags only |
| Mic | capture frames arriving, and whether they hold any signal: a stream of exact zeros for 2 s is "silent", not "working" (a real mic is never exactly zero; mute is wanted, not observed) | ar3: on a device with a mic of its own (`AudioSession::HasOwnMic`: iOS, Android), exact zeros for 2 s and a lease without a device are repaired like starvation; elsewhere arriving only (`got > 0`). Voice processing's exact zeros are its gating (echo suppression while the far end talks), not a fault, once the unit gave a signal since it opened (AR012, v0.34.2) |
| Output route | iOS: `currentRoute.outputs`. Android: `getCommunicationDevice()` from API 31, `isSpeakerphoneOn()` before, read back through the host | not read back; Android records what it asked for |

**When:** on the call's one-second tick, and at once on every OS notice: a route change, an interruption's end, the
product active again, audio focus back, a device added or removed (Android: an `AudioDeviceCallback`, not registered
today).

**Paused:** while the OS is observed to hold the audio (an interruption that has not ended, a focus loss), while a route
change or an audio rebuild is in flight, and before the call's devices first opened. A pause ends with the notice that
ends it — or, under O1, with the observation that the take is over: the product is active, the session can be activated
again and no other audio plays. An "ended" that never comes (R2, R11) therefore does not keep the call silent; the engine
tries to reclaim the session on the tick, with the backoff below.

**Repairs** (one per mismatch, then backoff 1 s, 2 s, 4 s … up to 30 s; a success or a change of what is wanted resets
it). iOS's session mismatch is left alone after three repairs that changed nothing, as the OS's own state, and still
told; a change after that is repaired at once (AR014):

| Mismatch | Repair |
|----------|--------|
| Session not active or not ours, and the take is over | reactivate (the resume path), then reopen the devices if they gave nothing |
| Session settings rewritten (iOS category / mode / options; Android mode) | re-apply the call's settings (`ActivateForVoip`'s configure), not a deactivate / activate cycle |
| Route is not the wanted one | re-apply the route (iOS `overrideOutputAudioPort`; Android `setCommunicationDevice`, or `setSpeakerphoneOn` before API 31); done only when the OS reports it |
| Mic silent or starved | re-apply the session, then reopen the capture (the existing reopen path) if it is still silent at the next step |

**Honest** (I2): a mismatch still there after 3 repairs (or 10 s) is reported in `MediaEngineHealth` (which device, what
is wrong, since when), and the call tells the other side it is on hold while the session is not ours. It goes on being
retried at the backoff's cap; the report clears when it is mended. Built (ar3): `MediaEngineHealth::reconcile_device`,
`reconcile_observed` and `reconcile_ms` (the oldest reported mismatch, published by the platform's step), and
`os_has_session` (`AudioSession::IsInterrupted`, which the reconciliation also sets: a phone call without the focus).
The hold follows `IsInterrupted`, which a product reads already.

**Told in logs and metrics:** each mismatch, once when it starts and once when it ends:
`reconcile <device> wanted=… observed=… action=… attempt=n` (file log); `device.reconcile` with the device, the outcome
(`mended`, `gave_up`) and how long it lasted (fixed words, no names).

**Never:** re-apply on a timer without a mismatch (A7); act on our own flags as if they were observations; fight the
system's UI (a route the person chose there becomes the choice); take the session from a phone call that is still on.

**Tested by:** B3 (a mic that gives silence, a route that fails, a stream that stops), B4 (each rule's variants; D8
rewrites), against I1 (mended within its time) and I2 (reported when not).

## Device check list

Run by hand on our own phones ([AR008](DECISIONS.md#ar008--certainty-from-our-own-tests-never-from-logs-of-peoples-phones)),
in a call between the phone and another device, both on a build whose comms version is written down. A person at the
phones listens and acts; the logs can be captured over USB at the same time. Each step records:
heard each way (by ear: yes / no, and seconds to recover), what the engine reported (the phone's own file log), and
whether the rule it checks held. A result marks the rule **Seen** with its date, or changes it.

**Android** (first: the Moto, Android 9 / API 28, with a jack; also a tablet on Android 8.1 — both on the pre-31 route path):

| # | Step | Checks |
|---|------|--------|
| 1 | A call; speak both ways | baseline |
| 2 | Mid-call, play a video in another app for 10 s, then stop it | A1 (gain comes?), I1 |
| 3 | Mid-call, receive a phone call; decline it. Again; answer it, talk, hang up (needs a SIM) | A1, I1, I2 |
| 4 | Toggle the speaker five times quickly | A7, the route read back |
| 5 | Connect a Bluetooth headset mid-call, then turn it off (needs a headset) | A4, A5, I1 |
| 6 | Plug and unplug a wired headset, if the phone has a jack or an adapter | A4, A8 |
| 7 | Put the product in the background for 30 s, then back; lock the screen for 30 s, then unlock | D5, A1 (gain in the background?), A9 |
| 8 | Start the assistant mid-call; dismiss it | A1, A3 |
| 9 | Let an alarm or timer ring mid-call; stop it | A1 |
| 10 | Hang up while another app's video plays; call again at once | I3, I4 |
| 11 | Revoke the mic permission mid-call in settings (the process dies); grant it again, start the product, call again | D7: the other side sees the call end, not a silent call; the next call is clean (I3) |

**iOS** (when an iPhone is at hand): the same steps, plus Siri mid-call (R2: no "ended"), Control Center's route picker
(R12, the person's choice), coming back from the background after another app's video (R11), and each step under O1
and, if the build uses CallKit, O2 (R6, R7).

The plan does not wait for these runs; until a rule is Seen, its variants are what the code is tested against.

## The matrix (ar2)

`media/testing/CallMatrix` (`RunMatrixCase`) runs one case: a disruption at a moment, under an owner of the session,
and reports each invariant held, red, or not measured. The tests list the cases: `ios_matrix_test` (D1–D5, D8 on the
emulated iPhone, O1 and O2), `android_matrix_test` (D1, D3, D5, D8 on the emulated Android phone, O3) and
`device_fault_matrix_test` (D6 on the fault backend, separate devices and the voice pair).

- **One phone and a far end.** `AudioSession` is process-wide, so one process holds one phone: the phone is an engine
  on the fault backend, moved by its emulated OS; the far end is plain Opus that sends its tone and hears what reaches
  it (`PhoneCallRig`). Two engines would share one session and hide what one does to the other.
- **The moments.** M2 connecting (the disruption right after the start), M3 in the call (once both hear), M4 during a
  reopen (`RequestAudioDeviceReopen`, then the disruption), M5 during the hang-up (the disruption while the ended
  call cleans up; the next call is checked), M6 between calls, M7 at the redial (the disruption before the next
  start, ending after it). M1 ringing is the calls module's (`CallRingtone`, D8): its cases are that module's.
- **Read-outs.** I1: both directions of the hearing check (B1) — the phone's from what its speaker played, the far
  end's from what it decoded — within the budget from the disruption's end, then held for 1.5 s (past the check's
  hold). I2: within its budget of the disruption's start, the OS holds the session (`AudioSession::IsInterrupted`) or
  the engine's health says the mic is lost, unavailable or missing; ar3's reconciliation state joins this. I3: the
  ledger (B2) after the hang-up equals a fresh process's. I4: no holder and nothing stuck in the arbiter within its
  budget. I5: the start, the hang-up and the engine's health read (as a product's screen reads it) each return within
  the control budget.
- **Between calls.** The hearing check holds its last reading (`HearingMeter::kHoldMs`); after a hang-up the runner
  waits until neither side hears, and each call's start resets both meters (a meter fed again keeps its last reading
  until its first window ends), so the next call is measured from its own audio, not from the one before. A control case
  (`Nothing`, no disruption) runs at every moment on each platform: a red there is the runner's.
- **Known reds.** A red of a recorded finding is listed in its test's `kKnownReds` (a name pattern, the invariant,
  the finding): it runs, is printed, and is not asserted; every other red fails the test. Each line goes when ar3
  fixes its finding. Each case prints one `MATRIX <name> …` line with its measurements.
- **Two sets.** The full product is 663 cases, about 40 CPU-minutes (each case is about 3.5 s of fixed waits: the
  call heard, the honesty and quiet windows, the check's hold, the 1.5 s of hearing kept). CI runs a chosen set of 77
  (`kCi` in each test, about 30 s on 12 cores): the control at every moment, each disruption once in the call, each
  finding's red moments, the CallKit paths, a take across the hang-up and between calls, each device fault once per
  path where it bites. The rest carries the ctest label `matrix-full` and runs by hand (`ctest -L matrix-full`); ar4's
  seeded sequences (B6) take over the breadth. A first run of the whole product found every red at M2–M4 and M7, and
  none of I3 or I4 beyond G8.

## Findings

Found while looking into 2026-11-19 and in the 2026-12-01 inventory; recorded so the tests cover them.

### In this repository

Each is covered by a case of the matrix and fixed in ar3 (by reconciliation or beside it).

| Finding | Where | Covered by |
|---------|-------|-----------|
| An ended call's audio thread that never returns keeps the mic from every later call (the leases are released only after the joins, and the join has no limit). **Fixed (ar3):** a stopping session's join still waiting after 1 s lets its devices go (`AudioLeaseHandle::LetGo`): unheld at once, never reopened, closed once the thread is out and the leases go. Draft #9 let go per owner in the arbiter; per lease needs no owner table. Open for the phones (ar5): a second mic endpoint beside a wedged one on iOS | `MediaEngine.cpp` `FinishRetired`, `JoinThreadWatched`; `AudioIo::LetDevicesGo` | B3, I4 (G8) |
| A device read or write that never returns blocks the engine's health read, and with it the engine's lock: the lease holds its lock across the OS call, and `ReadHealth` asks the lease whether it has a device. **Fixed (ar3):** the health read takes neither the lease's lock nor `AudioIo`'s: it reads the leases' device flags through the handles `AudioIo` publishes when its leases change, and atomics (the voice unit's underruns as the playout thread last read them) | `MediaDeviceArbiter.cpp` `AudioDeviceLease::Read` / `Write` / `HasDevice`; `AudioIo::ReadHealth` | B3, I5 (G9) |
| `TryResume` under CallKit never calls `setActive:YES`; it trusts `g_system_active`, which a non-call interruption may leave stale either way (R7). **Fixed (ar3):** an interruption that begins clears CallKit's activation (no `didDeactivate` follows another app's take); at the retry chain's tick, with the app in front and no other audio playing, the engine activates the session itself (`without_callkit=1` in the resume line); a reopen later in the call no longer waits for CallKit's `didActivate` (only the call's first activation does). Open for the phones (ar5): iOS accepting `setActive:YES` from a CallKit app that CallKit has not reactivated | `IosAudioSession.cpp` `TryResume`, `ActivateForVoip`, `OnInterruptionBegan` | B4 (R7 variants), I1 (O2) (G2) |
| Under O1, an interruption whose "ended" never comes (R2) or comes only as an app-active notice (R11) leaves the call silent: nothing tries again unless the flag's end handler runs | `AudioSession_Ios.mm` interruption and app-active observers | B4 (R2, R11 variants), I1 (O1) |
| Every voice-processing open calls `ActivateForVoip`, bumping the session generation (a resume in flight then reads Stale; an interruption whose "began" step is still queued is dropped as another session's). **Fixed (ar3):** the generation moves when a call's session starts, not at a reopen within it (`AReopenDoesNotDropAnInterruptionStillQueued`) | `VoiceProcessingIo_Apple.cpp` `Open` (`AudioSession::ReapplyVoip` since AR013); `IosAudioSession::ActivateForVoip` | B4, B6 |
| A retired session's `Deactivate` is skipped when a newer session activated since its retire began; `Deactivate` is the only path that clears the interruption flag besides a resume. **Mended by the reconciliation (ar3):** the skip is right (the session is the newer call's); a flag it leaves set is cleared by the newer call's reconcile step (Android: the focus asked again; iOS: the retry chain, which runs while a call has the session). `ARedialBeforeTheEndedCallsCleanupIsNotLeftOnHold` on both phones (Android's is red without the read-back) | `AudioIo::ReleaseSessionIfUnchanged` (gone with AR013: each session lets go of its own hold) | B2, I3 |
| Without voice processing, a session's start lets the mic go between the voice-pair attempt (`AcquireVoiceDuplex` holds mic and speaker, then releases both) and its plain mic lease; a second session starting in that gap takes the mic and the first is refused. Fix options: the arbiter falls back to separate devices under the holds it already has, or the backend says up front it has no voice-processing unit. **Fixed (ar3), the first:** `AudioLeaseRequest::separate_if_no_voice_unit`; `AudioIo` asks for it, so the mic is held from the attempt to the plain leases | `MediaDeviceArbiter.cpp` `AcquireVoiceDuplex`, `AudioIo::TryAcquireVoiceDuplex` | B3, I1 |
| **Set once, never re-checked** (Android): the speaker route is recorded as done whenever the host's call returns, though the host may have found no device or failed (A5); later activations skip the push, and nothing reads the communication device back. A device coming or going, or a mode reset (A6), is not noticed. **The mode fixed (ar3):** the call's reconcile tick (every second, `AudioSession::Reconcile`) reads the audio mode back through the host (`MediaHost::read_audio_state`) and sets the call's mode again when it was reset (`reconcile session` line, backoff 1 s doubling to 30 s); the call's mode is in communication on a device with an earpiece, and normal on a speaker-only one (its host keeps normal with the media role: the tablet playout note in DEVICE_NOTES), which is never "mended". The route too (ar3): the host reports where the call is heard (`HostAudioState::output`); the earpiece where the speaker was chosen, or the speaker where the earpiece was (a device with one), is pushed again as a route change around the devices (`reconcile route` line, backoff); a headset is the person's or the OS's choice and is never fought | `AudioSession_Android.cpp` `RouteSpeakerLocked`, `ActivateForVoip`, `Reconcile`; `AudioIo` (the repair queued like a tap) | B4 (A5, A6), I1 (G7) |
| The mic counts as working once PCM arrives, whatever it holds: the capture loop reopens only on starvation (`got <= 0`); a stream of digital silence after a route or mode change (A8, D8) is never re-checked. **Fixed (ar3)** where the device has a mic of its own (`HasOwnMic`; on desktop no mic, or a virtual one giving zeros, is normal): exact zeros for 2 s count as nothing arriving (from voice processing only past its warm-up and before any signal since it opened, as it gates its output: AR012, v0.34.2), and a lease left without a device is tried again once the phone has the permission to record (`AudioSession::RecordPermission`: the session's platform answers it, so the emulated phone does in tests, not the machine running them); both take the starvation path — a reopen at most every 2 s, a rebuild when a reopen brought nothing, `capture_lost` when the rebuild brought nothing | `AudioIo.cpp` `RunIo` | B1, B3 ("give silence"), I1 (G1, G5, G6) |
| iOS: the route override lasts only until the next route change (R12), and `ApplyRoute` runs only at activation, resume and a tap; the speaker choice is never updated from the OS, so a route chosen in the system's UI is reverted at the next activation | `AudioSession_Ios.mm` `ApplyRoute`, `SetSpeakerphoneOn`, route observer | B4, I1 |
| A speaker tap queued for the capture thread is dropped by a media restart (`DropPendingRoute` in `ReleaseAudioLocked` and `StartCaptureLoop`) and never reaches the OS. **Fixed (ar3):** a retired session's waiting route change is taken out (`AudioIo::TakePendingRoute`) and runs in the next session of the same call; a session of another call drops it (`DeviceFaultRouteTest`) | `MediaEngine.cpp` `Retire`, `RunCarriedRoute` | B3, I2 |
| Coming back re-checks nothing unless the interruption flag is set (iOS `DidBecomeActive`; Android `NotifyHostResumed` only re-asks a focus lost for good), and a refused or delayed focus grant (A3) never marks the call interrupted. **Fixed on Android (ar3):** a focus lost for a moment is asked for again at the return like one lost for good; the reconcile tick asks for a lost focus again once no other app plays (`reconcile focus` line), and reads the phone's mode: a phone call (mode in call) holds the call even without the focus, and its end restores the call's route and mode | `AudioSession_Ios.mm` app-active observer; `AudioSession_Android.cpp` `NotifyHostResumed`, `Reconcile` | B4, B5, I1 (G4, G10) |
| A session rewritten by someone else in the process (D8: SDL, R10) is not re-applied: the route-change observer only logs. **Fixed (ar3):** the port reads the category, mode and route options back (`IosAudioSessionPort::ReadSettings`); at a category-change notice and on the call's reconcile tick, settings that are not the call's are set again with its route (`reconcile session` line, backoff), and a category without input reopens the mic. A session deactivated by someone else is mended by the starved mic's reopen (G1). **Narrowed (AR014):** what the call needs is read (a category with input, the output it chose), not the mode or the Bluetooth bit, which the OS may report its own way (G12) | `IosAudioSession.cpp` `OnRouteChange`, `ReconcileSettings` | B4 (R10), I1 (G3) |
| A ringtone started during a live call opens a second SDL device, whose open and close rewrite the call's iOS session (R10): to Playback (no input) beside a voice-processing call, or PlayAndRecord + DefaultToSpeaker beside an SDL one. Whether to ring during a live call is the product's (below). **Fixed (after ar3):** on iOS SDL leaves the session to `AudioSession` (pp-cpp-sdl's `PP_SDL_AUDIO_SESSION_MANAGED_BY_APP`, set in `SdlAudioBootstrap_Ios.cpp`); the incoming ring takes the session itself (`AudioSession::ActivateForRing`: Playback, mixing with and ducking other apps), and while a call has the session it changes nothing there; its release never ends a session a call took | `modules/calls/audio/CallRingtone`, `IosAudioSession.cpp` `ActivateShort` | B4 (R10, D8), I1 |

Reproduced on the emulated iPhone (`media/tests/ios_phone_test.cpp`; each case skipped, naming its gap, until ar3
fixes it):

- **G1** — a mic that failed or went silent in the background (R4) is not reopened at the return to the front: the
  far end hears nothing. Always when "ended" arrives in the background; otherwise by timing, on both paths (the
  separate path recovered on Linux and failed on the macOS runners). The coming-back and digital-silence findings
  above. Fixed in ar3: the silent or failed mic is reopened like a starved one, so the reopen that works is the
  first after the return.
- **G2** — another app's take of a CallKit session that CallKit never activates again (R6 interrupted, R7 never):
  the call stays silent. The `TryResume` under CallKit finding. Fixed in ar3.
- **G3** — a session rewritten by someone else is not undone: to PlayAndRecord + DefaultToSpeaker the call stays on
  the speaker; deactivated, it stays without its mic; to Playback it comes back only when the starved mic's reopen
  (which activates again) wins the race. The rewritten-session finding. Fixed in ar3: a rewrite is undone at its
  notice; a deactivation is mended by the starved mic's reopen.

Reproduced on the emulated Android phone, under `AudioIo` alone (`media/tests/android_phone_test.cpp`; skipped the
same way):

- **G4** — a transient focus loss with no gain after it (A1 "never comes") keeps the call on hold for good: only a
  loss for good asks for the focus again when the user is back (the app in front, a speaker tap). Fixed in ar3: a
  transient loss is asked for again too, at the return and at the reconcile tick once no other app plays.
- **G5** — a mic that gives exact zeros is never reopened: the starvation rules see data. After a route change (A4
  "zeros"), a mode change (A8, so also A6), or in the background without the microphone service (A9), the far end
  hears silence for the rest of the call. Fixed in ar3 (the digital-silence finding).
- **G6** — a mic whose reopen failed (an open refused in the background, A9 "fails") is not tried again: its lease is
  held without a device, so the waiting path never runs, and nothing asks for a reopen at the return. Fixed in ar3: a
  lease without a device is tried again like a starved mic.
- **G7** — a mode another app resets (A6) is not noticed: the call's mode comes back only with the next reopen. In
  part since ar3: where the reset silences the open mic (A8, the common phone), the silent mic's reopen sets the
  mode again; a reset that leaves the mic working is set again by the reconcile tick's mode read-back (ar3).

Reproduced on the fault backend (`media/tests/device_fault_matrix_test.cpp`):

- **G8** — an ended call whose mic read never returns keeps the mic: the redial gets its speaker and no mic (draft
  #9's case, `DeviceFaultRedialTest`). The stuck-thread finding above. Fixed in ar3.
- **G9** — a device read or write that never returns holds its lease's lock, and the engine's health read waits for
  it (`AudioIo::ReadHealth` asks the lease `HasDevice`) while holding the engine's lock: every engine call behind that
  lock waits too, inbound packets included, until the device returns. I5 (the health read past its budget) and I2
  (nothing says the call cannot be heard) at M3 and M4, on both paths. Fixed in ar3.

Reproduced in the matrix (`media/tests/android_matrix_test.cpp`), beside G1–G9 at more moments:

- **G10** — a call without the focus (refused or delayed at its start, or asked during a phone call) is not told when
  a phone call takes the audio: nothing marks it interrupted (I2 at M3, M4). When the phone call began at the call's
  start or before its redial, the call's mic is not reopened after it: a gain that follows no loss reopens nothing
  (I1 at M2, M7). The coming-back finding's refused or delayed grant. Fixed in ar3: the reconcile tick reads the
  phone's mode through the host; a phone call holds the call (focus or not), and its end reopens the mic and restores
  the call's route and mode.

Found on a device (iPhone calls, 2026-12-16), reproduced on the emulated phone and the tones' session tests:

- **G11** — the live session was one flag that every user of it set and cleared: a call's engine, each
  voice-processing open, the caller's ringback. Any one's release ended it for all. An ended call's engine retiring
  after a quick redial's ringback began released the session under the ringback (silent), and a ringback stopping
  while it activated released it under the live call. With the flag off, a Speaker tap was only stored and route
  changes and the reconciliation were skipped: the call stayed on the earpiece. Four guards stood in for ownership
  (the engines' generation, the ringback's tone hold with media's 2 s wait, the release-retry generation, the
  ringback's release flag). Fixed (AR013): holds — each user holds the session and lets go of its own; the last
  release ends it. `AnEndedCallsLateReleaseLeavesTheRingbackTheSessionAndTheSpeakerTap`,
  `CallRingtoneSessionTest`.
- **G12** — a glitch in the call's sound every 30 s, the bars at Fair or Poor each time, on an iPhone 1:1 call.
  Not yet confirmed from the phone's log; the 30 s matches only the reconciliation's backoff cap. The session step
  compared the mode and two option bits with what the call set; a phone that reports its own choice of either (the
  open ar5 question above) is a mismatch no repair changes, so the category was set again under the running call
  every 30 s (a route change: a gap, the jitter buffer refilled). Fixed (AR014): only what the call needs is
  compared, and a mismatch three repairs did not change is left alone. `IosOwnReportsTest`,
  `AStateTheOsKeepsIsLeftAfterThreeRepairsAndARewriteIsStillTakenBack`,
  `ASpeakerCallRewrittenToTheEarpieceIsTakenBack`. If the glitch stays, its cause is elsewhere: the log's
  `reconcile session` lines say.
- **G13** — under CallKit, another app taking the session after CallKit's activation but before the call's audio
  marked it in use: the interruption's note was cleared by the call's activation, which took CallKit's activation as
  still holding and set nothing active itself. The call started on a session the other app had; the "ended" found
  nothing interrupted, and the mic gave nothing for the whole call. Seen as an intermittent red in the full matrix
  (`OtherAppEndedOnReturnMicWorks_Connecting_CallKit`, `Assistant_Connecting_CallKit`, about a third of runs since
  ar3), never in CI's set. Fixed (AR007 applied at the start): an interruption ends CallKit's activation whenever it
  comes; the call's start then activates the session itself, without waiting for a didActivate that R7 says does not
  come, and starts interrupted while the other app has it. `AnotherAppTakingACallKitSessionBeforeTheCallsAudioIsNotLost`
  (red every run before).

- **G14** — an iPhone's Speaker tap that did not take, the call staying on the earpiece, mostly after an earlier
  call (no log). Two calls in a row on the emulated phone (the first in the app or under CallKit, its release on
  time, late or never; the next in the app, after a ringback or under CallKit) left nothing that stops the tap. Left
  open on the real phone: what CallKit does to the route (R13). With its activation late, the call went to the
  earpiece; where iOS drops the override, the reconciliation took the call back to the speaker within a second, but
  where it still counts the override as set, the same override again changed nothing: neither a tap nor a repair
  took. Fixed: with Speaker chosen and the call on the earpiece, the override is cleared before it is set again.
  `IosCallKitRouteTest` (red before under `OverrideKept`), `IosSpeakerAfterACallTest`. Whether R13 is the phone's
  cause is not known; the log's `SetSpeakerphoneOn`, `route change` and `ActivateForVoip … timed_out` lines say.

Not reproduced: the R12 speaker finding on iOS — the call's speaker choice is also in its category
(`DefaultToSpeaker`), so the route comes back to the speaker after a headset comes and goes.

### Handed to their owners

Outside this repository ([AR010](DECISIONS.md#ar010--the-scope-follows-the-repositories)); the engine survives each
(D8, reconciliation).

| Finding | Owner |
|---------|-------|
| SDL's iOS `session_active` sticks once set: `COREAUDIO_CloseDevice` updates the session while its own device still counts as open; `UpdateAudioSession` counts only SDL devices, so a stream opened beside a voice-processing call sets the category to Playback. Fixed in pp-cpp-sdl v1.1.0, with a hint by which an app manages the session itself; this repository sets it on iOS | pp-cpp-sdl |
| A product rings for an incoming call during a live call (the ringtone itself, and its session rewrite, are this repository's: above) | the product |
| A product's Android glue records a route as set when no communication device was found, ignores the focus request's result, and keeps its routing decisions out of its file log; its microphone foreground service (A9) | the product |
| A product's screens must render the engine's honest state (I2), including each person's hold in a group: `MediaEngineHealth::os_has_session`, `capture_lost`, `mic_missing_ms`, and a mismatch the reconciliation could not mend (`reconcile_device`, `reconcile_observed`, `reconcile_ms`) | the product |
| A product's Android host should answer `MediaHost::read_audio_state` (the audio mode, whether another app plays, and where the call is heard: the communication device, API 31+): without it the reconcile tick reads nothing, and a mode reset, a dropped speaker route or a phone call without the focus waits for the user's return | the product |
| Whether a product adopts CallKit is its choice; the engine needs neither answer | the product |

## Open questions

- Reconciliation: the repair budget (3 tries / 10 s) against I1's time; how to tell, under O1, that a take is over when no notice comes
  (R11) without stealing the audio from a phone call (the session's own hints first; a failed activation backs off).
- I1's 3 s and I2's 2 s: right for a phone coming back from the background? Fixed in ar2 from what the code can promise.
- Where the hearing check's tone sits so voice processing and Opus do not remove it — in tests and lab nodes there is no
  voice processing; on a phone the check is by ear.
