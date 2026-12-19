# Audio resilience — decisions

<!-- Moved here with the comms modules, 2026-12-06; earlier history is in the repository it came from. Reshaped
2026-12-12 for this repository (AR007–AR010). -->

Prefix **AR**. Status lives in [CURRENT_STATE.md](CURRENT_STATE.md); spec in [DESIGN.md](DESIGN.md).

---

## AR001 — Test the class, not the incident

**Date:** 2026-11-20  
**Status:** Accepted as direction (Hongwei, 2026-11-20); **amended 2026-12-12** (Hongwei): the session a product owns, without CallKit, is the matrix's baseline (AR007)  
**Context:** 2026-11-19, iPhone: after another app's video took a call's audio, the call never recovered, and every later call sent silence until the app was force-quit. A fix for that one path would leave the reasons nothing caught it — no hearing check, no OS in any test, nothing checking what a call leaves behind.  
**Decision:** Cover failures where the OS or the audio hardware takes, breaks or holds a call's audio as a class: a matrix of disruptions × moments × who owns the session ([DESIGN § The model](DESIGN.md#the-model)), checked against five invariants (I1 recovery, I2 honesty, I3 clean slate, I4 no hostage devices, I5 control never blocks) at the cheapest tier that can host each case. Incidents feed the matrix (§ Findings) instead of getting one test each.  
**Rationale:** The incident broke four invariants at once; tests for one symptom would have missed the others. Invariants checked over random sequences find what nobody wrote a scenario for, as the network chaos suites do for paths.  
**Alternatives rejected:** Reproduce the incident and add its regression only (narrow; leaves the class open). Rely on dogfood (finds these, but late and without a way to replay).

---

## AR002 — The emulator is a model of the OS, every rule with its evidence

**Date:** 2026-11-20  
**Status:** Accepted 2026-12-12 (Hongwei), **amended**: evidence comes from our own phones, and where it is missing the code handles every variant (AR008)  
**Decision:** The platform audio emulator (B4) is a model. Each of its rules is written down with its evidence — **Doc** (the platform's documentation), **Seen** (one of our own phones showed it, in a run of the device check list), or **Assumed** ([DESIGN § The emulator's rules](DESIGN.md#the-emulators-rules-and-their-evidence)). An observation on our phone that disagrees with a rule changes the rule first, then the tests. A rule that is not Doc or Seen has its **variants** written down (what else the OS might do), and the emulator runs the matrix under each.  
**Rationale:** The bugs worth finding sit where our model of the OS differs from the OS. A lab that silently encodes our assumptions would pass exactly where the product fails; written evidence makes the model's weak spots visible, and running every variant makes the code correct whichever one the OS does.  
**Alternatives rejected:** An emulator without stated rules (unreviewable fidelity); device-only testing for OS behaviour (no replay, no CI).

---

## AR003 — Hearing is measured, not inferred from packets

**Date:** 2026-11-20  
**Status:** Accepted 2026-12-12 (Hongwei)  
**Decision:** Tests that claim audio works check that a known tone sent by one side is present in what the other side decodes (B1), per sender. Packet and frame counters (`rx_audio_frames`, `tx_audio_frames`) stay as diagnostics, never as proof of hearing. The tone comes from a device backend, so it works in gtest and in this repository's lab nodes alike.  
**Rationale:** The engine sends a frame every packet length whatever happens (silence while interrupted, muted or without a mic — by design, V067), so counters stay healthy on a call nobody can hear. That was the state of the 2026-11-19 redial.  
**Alternatives rejected:** A non-zero decoded level (noise and comfort sounds pass); counting non-silent Opus packets (says the sender sent speech, not that the receiver played it).

---

## AR004 — Split AudioSession into a portable core and an OS port

**Date:** 2026-11-20  
**Status:** Accepted 2026-12-12 (Hongwei); **moved earlier** by AR009 (it is the test bed, not the last refactor)  
**Decision:** The session logic in `AudioSession_Ios.mm` (activation, resume and retry, the CallKit-owned path, voice clips, deactivation) moves into portable C++ over an OS port (session calls in, notifications out). The port has two implementations: AVFoundation on iOS and the emulator everywhere. Android's session and focus (`AudioSession_Android.cpp`, `AudioFocusInterruption`) follow the same shape. The split lands in small steps, each behaviour-neutral, the fault backend and the hearing check in place first to watch it.  
**Rationale:** The iOS logic decides recovery and has no test at all; it only builds for iOS. `ResumeRetryChain` showed the pattern works here. Without phones in CI, the emulator is the only place the session logic can be exercised on every change (AR008).  
**Alternatives rejected:** Test on the iOS simulator (its audio session does not reproduce interruptions faithfully, and CI has no iOS test job); emulate one level lower by faking AVFoundation symbols (brittle, Objective-C only).

---

## AR005 — What needs no refactor comes first

**Date:** 2026-11-20  
**Status:** **Superseded by AR009** (2026-12-12)  
**Decision (as it was):** the hearing check, the cross-call ledger and the fault backend first, then the emulator, then lab OS events and random sequences.  
**Why superseded:** it put the emulator and the reconciliation late, behind work whose purpose was to watch them. With no phone in CI and no logs to rely on (AR008), the emulator is what gives certainty, and reconciliation is what makes the call recover without CallKit (AR007).

---

## AR006 — A call reconciles its devices

**Date:** 2026-12-01  
**Status:** **Accepted 2026-12-12** (Hongwei) as the project's core mechanism (was its last phase)  
**Amended by AR015** (2026-12-18): the session's reconciliation runs in the audio owner  
**Context:** Phones report a mic that does not record and a speaker choice that is not in effect, with hardware that works. The 2026-12-01 inventory ([DESIGN § Findings](DESIGN.md#findings)) found the common shape: a call decides its device state once, at an event (start, activation, a tap), and nothing compares it with what the OS has afterwards, so anything that changes it later (another holder's session rewrite, a route change, an OS reset, a dropped tap, an interruption that ends without saying so) stays wrong until the call ends.  
**Decision:** A call keeps what it **wants** of its devices (the session its own, mic recording, the output route, camera on, video sent) apart from what it **observes** — measured by effect (whether the session is active and ours, capture frames and whether they hold any signal, the OS's current route and session settings, camera frames, frames sent), never by our own flags — and reconciles them: on its one-second tick and on every OS notice (route change, interruption end, app active, focus back, device added or removed), a mismatch is logged, repaired once, and retried with backoff; repeated failure is reported in the engine's state so the product can say so. Nothing is re-applied blindly ([DESIGN § Device reconciliation](DESIGN.md#device-reconciliation-ar006)).  
**Rationale:** The findings are many paths to one gap; fixing each path leaves the next one open, as with the invariants (AR001). Observing effects catches the cases nobody listed (an OS that resets a mode, a backend that rewrites a category, an "interruption ended" that never comes), and acting only on a mismatch keeps the repairs from causing glitches of their own (re-pushing an unchanged route kills an AAudio capture on some phones). It is what I1 (recovery) and I2 (honesty) ask for, and the only way a call recovers when nothing outside it does (AR007).  
**Alternatives rejected:** Fix each finding where it is (the class stays open; each fix needs its own trigger). Re-apply everything on a timer (glitches audio, and fights the OS and the person's choices in the system's UI). Leave recovery to the person (the call looks fine while the far side hears nothing; I2).

---

## AR007 — The session a product owns is the baseline; CallKit is never relied on

**Date:** 2026-12-12  
**Status:** Accepted (Hongwei, 2026-12-12)  
**Context:** On iOS a call's audio session is owned either by the product (O1) or by CallKit (O2). Earlier this project noted that CallKit would likely have kept another app's video from taking the 2026-11-19 call (rule R6) and left adopting it to the product. A product may or may not use CallKit, for any call, and R6 itself is an assumption.  
**Decision:** The engine's audio is correct for a session the product owns, with no CallKit: every case of the matrix holds its invariants under O1. CallKit (O2) is a supported owner and a column of the matrix, but no invariant depends on it: nothing here assumes CallKit prevents an interruption, resumes a session or reports a route. Android's audio focus (O3) is the same: what the OS grants is observed, never assumed.  
**Rationale:** This repository's promise is robustness under conditions it does not control. A guarantee that holds only when a product adopts a platform feature is the product's, not ours. Under O1 the OS will take the audio (another app's media, Siri, an alarm) and may never say it gave it back (R2); the engine must find that out and act (AR006).  
**Alternatives rejected:** Recommend CallKit as the fix for interruptions (moves the guarantee out of this repository, and rests on an assumed rule). Treat O1 as a degraded mode (it is the common case for calls placed in a product).

---

## AR008 — Certainty from our own tests, never from logs of people's phones

**Date:** 2026-12-12  
**Status:** Accepted (Hongwei, 2026-12-12)  
**Decision:** What this project knows about the OS comes from the platform's documentation, from our own phones (the device check list, run by us), and from tests. It never waits for a log from a person's phone: a field report is a hint that adds a case to the matrix, not evidence a fix waits for. Where the OS's behaviour is not documented and not yet seen on our phones, the code is written to be correct under every variant (AR002), and the emulator runs each. A device check list run on our phones confirms the model; the plan does not stop when no phone is at hand.  
**Rationale:** Waiting for logs ties robustness to the people who hit the bug, and the 2026-11-19 log was never collected. Code that is correct under every plausible OS behaviour needs no log to be right.  
**Alternatives rejected:** Collect field logs before deciding a fix (slow, depends on the person, and settles only the one path the log shows).

---

## AR009 — The order: what gives certainty first, then the core, then breadth

**Date:** 2026-12-12  
**Status:** Accepted (Hongwei, 2026-12-12); supersedes AR005  
**Decision:** [PHASES.md](PHASES.md) follows this order: (1) the design (this reshape), and, alongside, a baseline run of the device check list on our own phones; (2) the test bed — the fault backend (B3), the hearing check (B1), the cross-call ledger (B2), and the OS port with its emulator (B4, AR004), all behaviour-neutral; (3) the matrix in gtest, every red case recorded; (4) reconciliation (AR006) and the fixes it covers, until the matrix is green; (5) the lab's OS events and seeded random sequences; (6) the device check list again.  
**Rationale:** The test bed comes before any behaviour change so each fix is shown red, then green. Reconciliation is the mechanism most findings need, so it comes before point fixes; point fixes that remain (an ended call's stuck thread, the mic gap) land as its repairs or beside it, each with its case.

---

## AR010 — The scope follows the repositories

**Date:** 2026-12-12  
**Status:** Accepted (Hongwei, 2026-12-12)  
**Decision:** This project covers what this repository owns: the media engine, the device arbiter, the iOS and Android session logic, voice processing, and the invariants as the engine's contract. I2 (honesty) is the engine's promise of a truthful audio state — whether this side can send and play, and why not — in `MediaEngineHealth`; how a product shows it is the product's. A product's own parts (its ringtone, its platform glue for routes and focus, its call screens, whether it uses CallKit) and SDL's audio backend (pp-cpp-sdl) are outside: findings there are handed to their owners ([DESIGN § Findings](DESIGN.md#findings)), and the engine is made to survive them (a session rewritten by someone else is a mismatch AR006 repairs).  
**Rationale:** The project moved here with the modules; its earlier scope included a product's screens and lab. A lower repository names no product and cannot test one; it can promise its own behaviour under anything they do.

## AR011 — The call's audio devices are their own component

**Date:** 2026-12-12  
**Status:** Accepted (Hongwei, 2026-12-12)  
**Context:** The engine keeps the call's data flow (encode, send, receive, jitter, decode, mix) and the handling of its audio devices (open, reopen, the voice-processing pair and its fallback, starvation, rebuilds, route changes, the OS session's activation, the reaction to the OS taking and returning the audio) in one class and on one capture thread. The resilience failures are in the second half and at its seam with call control (a hang-up or redial while a device hangs); the data flow kept working while nobody heard. Today that half can only be tested through whole calls.  
**Decision:** The device handling moves out of `MediaEngine` into **`AudioIo`**, one per media session ([DESIGN § The audio I/O](DESIGN.md#the-audio-io-ar011)): it owns the leases, the session's activation, the capture and playout threads' device side, every reopen and rebuild, and — in ar3 — reconciliation (AR006). It hands the call captured audio (or paced silence, saying why) and pulls the frames to play; it reports its state. The engine keeps the data flow and call control. Tests come in three layers: the data flow alone (PCM in and out, no devices); `AudioIo` alone against the fault backend and the emulated phones — where the matrix runs; and a few whole calls with the hearing check (the rigs), as the integration check, with the lab.  
**Rationale:** Each half is then small enough to be complete and tested alone (fast, deterministic), and the matrix exercises the half where the bugs are without a codec or a network in the way. The audio-path freeze did not stand against it (Hongwei: the plan must not block doing it right); it is lifted (Hongwei, 2026-12-12).  
**Alternatives rejected:** Keep testing the device handling through whole calls only (slow, and every case pays for a codec, a network and a far end). Split capture and playout into two device components (the voice-processing unit is one device for both, and echo cancellation needs the far end's audio as its reference).

## AR012 — Voice processing's exact zeros are a silent mic only before any signal

**Date:** 2026-12-16  
**Status:** Accepted, 2026-12-16 (v0.34.2)  
**Context:** ar3 took exact zeros for 2 s from a mic of the device's own (`HasOwnMic`) as a mic gone silent and reopened it (G5). G5's evidence is Android's `AudioRecord` after a route or mode change, or in the background (A4, A8, A9). On iOS the same rule ran on Apple's voice-processing unit, which gates its output: while the far end talks, a quiet listener's capture can be exact zeros. Past the unit's warm-up, that reopened it, and the reopen rebuilds the unit and cuts what is played for about a second. iPhone calls had ~1 s chops now and then (a device report, 2026-12-16). This was an open question in DESIGN.  
**Decision:** From a voice-processing unit, exact zeros count as a silent mic only when the unit has given no signal at all since it opened, past its warm-up (`CaptureStarvePolicy::Silent`). That is R4's unit opened in the background, which gives zeros for its life. A mic without voice processing keeps G5's rule. A unit that stops is still caught: no PCM is starvation, and the reconciliation sees a session rewritten or taken.  
**Rationale:** A working unit passes a room's signal at some point after it opens; from then on its zeros are its gating, and a reopen would cost every listener a chop. A unit that never gave a signal is the dead open R4 describes, and only a reopen brings it back.  
**Alternatives rejected:** Never counting voice processing's zeros (R4's dead open would stay silent for the rest of the call: the matrix's MicSilent cases). A longer window for voice processing (the chops get rarer but don't stop: a long monologue still gates the mic). Counting zeros only while the far end is quiet (it depends on how the unit gates, which the code cannot know, and adds a clock to the capture loop).

## AR013 — The live session is held, and each user lets go of its own hold

**Date:** 2026-12-16  
**Status:** Accepted, 2026-12-16 (v0.35.0); **amended by AR015** (2026-12-18): the holds become the audio owner's claims  
**Context:** G11. The live (VoIP) session was one flag that every user of it set and cleared: a call's engine, each voice-processing open, the caller's ringback. Any one's release ended it for all. Four guards stood in for ownership: the engines' generation counter, the ringback's tone hold with media's 2 s wait, the release-retry generation and the ringback's release flag. Each covered one race, and on iPhones a quick redial's ringback went silent and a live call stayed on the earpiece whatever Speaker said.  
**Decision:** `AudioSession::VoipHold`. Each user holds the session while it plays: a call's audio (`AudioIo`, its first open; let go after its threads end) and the ringback (from before its speaker opens). The first hold activates the session, and the last release deactivates it and clears the capture hints. A reopen applies the session's settings again (`ReapplyVoip`) without a hold of its own. A ringback handed to call media waits, at most 2 s, for the call's hold before it lets go, so the session does not end in between. The guards go. The incoming ring keeps its short activation (`ActivateForRing`), as voice clips do.  
**Rationale:** Ownership by count: no user can end another's session, whatever the order of starts and releases, and no wait is needed for one to finish before another starts. A Speaker tap takes whenever someone holds the session, the ringback included.  
**Alternatives rejected:** One more guard for each race found (the four already there missed two). One owner that the others hand the session to (the ringback, the engines of two calls and a call's rebuilds overlap in every order).

## AR014 — iOS's session is checked for what the call needs, and left once repairs change nothing

**Date:** 2026-12-16  
**Status:** Accepted, 2026-12-16 (v0.35.1)  
**Context:** G12: an iPhone call glitched every 30 s, the reconciliation's backoff cap. Its session step (AR006, G3) compared the category, the mode and two option bits with what the call set, and set the session again when any differed. A phone that reports a mode or a Bluetooth bit of its own (what iOS reads back under VoiceChat was an open question for the phones) is a mismatch no repair changes: the category was set again under the running call every 30 s, a route change each time.  
**Decision:** The session step reads what the call needs: a category with input (the mic), and the output the call chose. Speaker chosen: not the earpiece. Earpiece chosen: no "default to speaker" (a rewrite that moves the call to the loudspeaker); the loudspeaker itself is not a mismatch, as a device without an earpiece plays there. The mode and the Bluetooth bit are still set, not checked. A mismatch that three repairs in a row left the same is the OS's own state: left alone, still told (I2); a change after that (another rewrite) is repaired at once.  
**Rationale:** A repair runs under a live call and costs a gap, so it is spent only on what the person would notice: no mic, or the wrong output. Echo cancellation comes from the voice-processing unit whatever the mode. A rewrite in the process (R10, the case G3 was for) changes the category or the output, so it is still caught. The limit caps a wrong guess about what the OS reports at three repairs in a call's first seconds instead of one every 30 s.  
**Alternatives rejected:** Waiting for the phone's log before changing anything (the glitch stays meanwhile; the change is safe either way and the log still tells). Accepting every mode or option the OS reports (a rewrite that moves the call to the loudspeaker would stand).

## AR015 — One owner of the audio session, on its own thread, moving the OS toward one target

**Date:** 2026-12-18  
**Status:** Accepted (Hongwei, 2026-12-18); amends AR013 (the holds become the owner's claims)
and AR006 (the session's reconciliation moves into the owner)  
**Context:** G15–G18 (DESIGN § Findings), from one iPhone's second call after a first that went well. The person
answered in the app while the incoming ring held the session; the voice session's activation failed with "insufficient
priority" three times; the voice-processing unit, then the separate devices, failed to open; the call was on hold for
1.5 s, then came back on separate devices without echo cancellation for the rest of the call and never tried the unit
again. After a Speaker tap its mic read as digital silence, while the call's summary counted no time without a mic.
At the hang-up the devices took 1.1 s to close, the end tone found them busy and did not play, and the screen froze
for the same second. The session today has four actors that each act on the OS from their own thread: a call's hold
(AR013), the ring's and the voice clips' short activations (`ActivateShort`), and — outside this repository — the
system call a product must report for each incoming VoIP push, which it ends when it rings in the app itself. AR013
made the live holds right among themselves; the ring, the clips and the system call are not in that model, and the
order in which one actor lets go and the next one takes is left to timing.  
**Decision:** One **audio owner** per process (`AudioOwner`, portable, on its own serial thread) is the only code that
calls the OS's session and opens or closes the session's devices ([DESIGN § The audio owner](DESIGN.md#the-audio-owner-ar015)):

1. **Claims in.** Each user states what it wants and gets a handle: the call (its audio, its output choice), the
   ringback, the incoming ring, the end tone, a voice clip (play or record). A claim is posted and returns at once; a
   user that needs the devices waits on the owner's answer with a deadline, never on a lock the OS call holds. A claim
   the target does not serve is told so, and told when it is served.
2. **The OS's facts in.** What the OS says or is read to have: interrupted and its end, app state, the outputs the
   device has now and the one in use, the session's settings read back, media services reset, record permission — and
   **a system call is up / has ended** (reported to end at once, shown and pending, or the call's own), which a
   product tells the owner (on iOS, the call it reported for a VoIP push). The notice is a hint: the OS's answers are
   the truth, and the owner is correct without it, only slower.
3. **One pure function** gives the target from the claims and the facts: whether the session is active, its category,
   mode and options, the output, which devices (the voice-processing pair or separate ones) and who plays. Its table
   is in DESIGN and tested alone.
4. **Reconciliation moves the OS to the target** (AR006, now the owner's): one ordered step at a time — the streams
   the target drops close first, then the category changes, then the session activates, then the devices open; a
   failed step is a mismatch, retried with backoff. Ring to call is one category change on a session that stays
   active, after the ring's stream closed; never a release and a new activation.  
   *Amended 2026-12-18:* never a release and a new activation as a step; a refusal for priority
   while our own ring activation stands is repaired by letting that activation go and activating, at the first
   refusal, once no system call is up ([DESIGN § The system call](DESIGN.md#reconciliation-ordered-steps-toward-the-target);
   R14's variant `WhileMixableActive`).
5. **A system call is an input, not a surprise.** While one is up that the session was not given for, what is not
   active yet waits: no activation is tried, and a call not yet served is on hold and says so (I2). What is active is
   left alone: a second push during a live call puts nothing on hold by the owner's doing. When it ends, the owner
   activates; a refusal for priority is retried at short steps for a bounded time. Nothing waits on CallKit to do
   anything (AR007): the owner models what the OS forces.
6. **A fallback is a mismatch, not a state.** On a device with voice processing, separate devices without echo
   cancellation differ from the target; the owner tries the unit again when the cause that blocked it ends, then with
   backoff, at a moment the call is not losing frames.
7. **The mic's health is its level.** A mic counts as working when its frames carry signal above a floor no real mic
   reaches; open-but-silent is always reported (I2) and counted in the call's summary. It is repaired only when the
   silence is attributable: the device's own mic, and either no signal since it opened or silence that began just
   after a disturbance the owner knows of; a repair that changes nothing is not repeated at speed (AR014). A headset's
   own gate, and a voice-processing unit's gating after it gave signal (AR012), are never reopened.
8. **Closing is the owner's.** A stop cuts the call's flow at once and returns; the devices close on the owner's device worker;
   the next user (the end tone, the next call) queues behind the close instead of finding the devices busy. No thread
   but the owner's calls the OS session: a screen reads the owner's published state.
9. **Outputs come from the OS.** The owner reads the outputs the device has now; the output choice is one of them. A
   device with one built-in output has no choice to make, so no wish stays pending; headsets and Bluetooth are entries
   of the same list.

`AudioIo` (AR011) keeps the call's device side and asks the owner for its devices; `MediaDeviceArbiter` stays the
executor of leases under the owner; the platform session classes (`IosAudioSession`, `AndroidAudioSession`) become the
owner's OS ports, with the logic above them moving into the owner; the `AudioSession` functions a product calls stay
as thin posts and reads on the owner, deprecated by doc comment. The emulator gains the rules the incident needs
(R14–R17) and the matrix the system call's cases (D9).  
**Rationale:** The incident is four actors and one OS session with no one deciding the order: the ring's stream was
still closing when the call's activation ran, a system call the app had ended held the priority for over a second, the
fallback never went back, and a close on one thread froze a read on another. AR013 rejected a single owner because
holders overlap in every order; with claims the overlap is the input, not a hand-off: the owner does not need the
holders to agree, it computes one target from all of them. A pure target function is testable alone and in every
combination; ordered steps on one thread remove the races by construction instead of one guard per race (AR013's
lesson). It also gives one place to say why the audio is not what the call wants (I2).  
**Alternatives rejected:** A guard per finding — wait for the ring's stream, retry the activation, retry the unit
(each closes one path; the next actor reopens the class, as G11 showed). Making the ring a `VoipHold` (it is a Playback
session that mixes; the call needs PlayAndRecord: the conflict is the category, which only one decider can order).
Relying on CallKit to sequence the session (AR007). Moving only the device close off the UI thread (it already runs
on a retirement thread; the freeze came from another thread's read waiting on the OS while it closed).
