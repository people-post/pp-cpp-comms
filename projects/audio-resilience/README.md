# Audio resilience

<!-- Moved here with the comms modules, 2026-12-06; earlier history is in the repository it came from. Reshaped
2026-12-12. -->

**Status:** Design reshaped 2026-12-12 (AR007–AR011); ar1 (the test bed) in progress.  
**Owner:** Hongwei + agents  
**Stable refs:** [CALLS.md](../../docs/architecture/CALLS.md)  
**Related:** [p2p-av-calls](../p2p-av-calls/) (V060 hold, the call's audio), [media-client-layers](../media-client-layers/) (L016: devices with budgets, per-session media), [call-path-resilience](../call-path-resilience/) (the same idea for the network path)

## One-line goal

Make the engine's audio correct for the **class** of failures where the OS or the audio hardware takes, breaks,
rewrites or holds a call's audio — for a session the product owns, without CallKit — checked against five invariants
(recovery, honesty, clean slate, no hostage devices, control never blocks) in tests that run every variant of what the
OS might do.

## Why

iPhone, 2026-11-19, a 1:1 call whose session the product owned (not on CallKit): the caller switched to another app and
played a video. The far voice faded and went; it never came back after the video closed. The other side could not hear
the caller any more, and after a redial still could not, while the caller heard them. Force-quitting fixed it.

Nothing in our tests would have caught it: no test checks that the other side can **hear**, nothing plays the part of
the phone's audio system, and nothing checks what one call leaves behind for the next
([DESIGN § Coverage today](DESIGN.md#coverage-today)). And nothing outside the engine can be counted on to fix it:
CallKit is a product's option, the OS may never say the audio is ours again, and the log of that phone was never
collected. So the engine finds out for itself and repairs (reconciliation, AR006), and our tests — not people's phones
— are where we learn it works.

## Scope

| In | Out |
|----|-----|
| A hearing check: a known tone in, a per-person heard level out (gtest and lab nodes) | Audio quality (MOS, echo, loudness) |
| The five invariants as checks, under O1 first | Automating real phones |
| A device backend that injects faults at open / read / write / close | Video and the camera (a later round may reuse the matrix) |
| An emulator of the phone's audio system (iOS session, Android focus and routes) behind a port in `AudioSession`, every uncertain rule with its variants | A product's ringtone, platform glue, screens and CallKit choice (handed over: DESIGN § Findings) |
| The call's device reconciliation (AR006) and the fixes it covers | SDL's audio backend (pp-cpp-sdl) |
| Lab commands for OS events; seeded random sequences | Logs from people's phones as evidence (AR008) |
| A device check list run by us on our own phones | |

## Documents

| File | Tier | Purpose |
|------|------|---------|
| [DESIGN.md](DESIGN.md) | Spec | Coverage, the model, the invariants, the building blocks, the emulator's rules, reconciliation, the audio owner, the device check list, findings |
| [DECISIONS.md](DECISIONS.md) | ADRs | AR001– |
| [PHASES.md](PHASES.md) | Order | ar0–ar5 and ao (the audio owner) checklists |
| [CURRENT_STATE.md](CURRENT_STATE.md) | Status | Only place for phase status |
