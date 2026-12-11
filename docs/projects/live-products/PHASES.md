# Live products — phases

Ordering only; status lives in [CURRENT_STATE.md](CURRENT_STATE.md). One PR each. The gate for every step (LP005):
the golden traces (`modules/calls/hub/tests/live_traces`) unchanged or each difference explained, the comms lab's
C1–C10 green, and a mixed-version call with the released apps. Each PR checks the open PRs for version bumps
before taking one.

## P1 — The surface and the host (LP001)

- [ ] `LiveHost` from `CallStack`'s neutral part: the media engine and its adapter, the media plane
      (`CallMediaPlane` → `LiveMediaPlane`), the lent `LiveDevice`. `CallStack` builds on it.
- [ ] `modules/live/interface.txt` gains the session, its participants, views, events, ports, signals, ids and the data
      track's types (`[app]`), and `LiveHost` (`[composition]`).
- [ ] A test outside calls (`modules/live/hub/tests`) makes a session on a `LiveHost` with the simulator's network and
      exchanges data on a channel.

**Pinned:** every golden trace. **Risk:** low (a move and a list). **Size:** S–M.

## P2 — Signals inside the session (LP002)

- [ ] `LiveInBandSignals` on data channel 15: the codec, addressed signals, inbound to `OnSignal`. Pins for its bytes.
- [ ] A lab node without calls (`tools/lab`): a `LiveHost`, a session on a relay seat named on its command line,
      in-band signals, data on a channel. A scenario with three nodes.

**Pinned:** the new byte pins; calls' traces untouched (calls does not use it). **Risk:** low for calls. **Size:** M.

## P3 — Keys by epoch (LP003)

- [ ] `LiveKeyEpochs` in the session: first key, the minter on a leave (V002/V003), copies and resends, V068's hold.
      `ILivePolicy::RotateOnLeave`, `ILiveKeyStore`, the `LiveKeyCopy` signal (in band: wrapped for its participant).
- [ ] Calls on it: `CallMediaKeyExchange`'s mechanism and the coordinator in `CallSessionWorkflow` go; its key rows
      fill `ILiveKeyStore`; `LiveKeyCopy` ↔ `call_media_key`.
- [ ] The lab scenario: a leave rotates the key, and the leaver cannot open what follows.

**Pinned:** the rotation traces and `call_media_key`'s bytes. **Risk:** medium (resend timing, a leave during a
rotation). **Size:** M.

## P4 — The group's relay (LP004)

- [ ] `LiveGroupRelay` in the session: the owner, `{version, relay}`, the hand-over, the owner's retries through
      `RelayCandidates`, the pair-to-seat starter. The `LiveRelayMove` signal.
- [ ] Calls on it: machine 4 leaves `CallHopPath`, `CallGroupRelay` and `SoftMigrateLogic` go; `CallHopPath` answers
      `RelayCandidates` with V054's ranking; `LiveRelayMove` ↔ `call_group_relay`.
- [ ] The lab scenario: the relay's owner leaves and the next takes over.

**Pinned:** the group traces (2 → 3, the owner's leave, a seat lost). **Risk:** medium (LS009's change 7 and the
amendment of 2026-12-11 sit here). **Size:** M–L.

## P5 — Docs as built

- [ ] CALLS.md, live's docs and live-sessions' DESIGN say who holds what. The Status lines of DESIGN § Status lines.
