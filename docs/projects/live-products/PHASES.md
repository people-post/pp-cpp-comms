# Live products — phases

Ordering only; status lives in [CURRENT_STATE.md](CURRENT_STATE.md). One PR each. The gate for every step (LP005):
the golden traces (`modules/calls/hub/tests/live_traces`) unchanged or each difference explained, the comms lab's
C1–C10 green, and a mixed-version call with the released apps. Each PR checks the open PRs for version bumps
before taking one.

## P1 — The surface and the host (LP001)

- [ ] `LiveHost`: the media engine and its adapter, the lent `LiveDevice`, and of `CallMediaPlane` its neutral part
      (`LivePathsTransport`, the listen addresses); the rest of the plane stays calls'. `CallStack` builds on it.
- [ ] The doorway routes a hello by session id to the product that registered the session (a second registration
      of an id refused; ids namespaced per product, calls' `call:…`); calls registers its sessions and answers
      `session_open`, `takes_pair` and `load_key` for them as today.
- [ ] `modules/live/interface.txt` gains the session, its participants, views, events, ports, signals, ids and the data
      track's types (`[app]`), and `LiveHost` (`[composition]`).
- [ ] A test outside calls (`modules/live/hub/tests`) makes a session on a `LiveHost` with the simulator's network and
      exchanges data on a channel.

**Pinned:** every golden trace; the doorway's refusals. **Risk:** medium (the plane's split, the doorway's routing).
**Size:** M.

## P2 — Signals inside the session (LP002)

- [ ] `LiveInBandSignals` on data channel 15: the codec, the sender's signature over the session id and the signal's
      number checked against its admitted identity key, numbers that only go up, owner-only signals taken only from
      the owner, a second key for an admitted id refused, addressed signals, inbound to `OnSignal`. Pins for its
      bytes, and each kind's largest body within 728 bytes.
- [ ] A lab node without calls (`tools/lab`): a `LiveHost`, a session on a relay seat named on its command line,
      in-band signals, data on a channel. A scenario with three nodes, one where a member forges a signal, and one replaying an old one.

**Pinned:** the new byte pins; calls' traces untouched (calls does not use it). **Risk:** low for calls. **Size:** M.

## P3 — Keys by epoch (LP003)

- [ ] `LiveKeyEpochs` in the session: the first key, identity keys on `Admit`, the minter from the shared owner rule
      (the smallest identity while released apps expect it), copies to those not yet seen under the epoch, V068's
      hold. `ILivePolicy::RotateOnLeave`, the carrier's resend schedule, `ILiveKeyStore`, the `LiveKeyCopy` signal (in
      band: wrapped for its participant).
- [ ] Calls on it: `CallMediaKeyExchange`'s mechanism and the coordinator in `CallSessionWorkflow` go; its key rows
      fill `ILiveKeyStore`; `LiveKeyCopy` ↔ `call_media_key`; resends at 2, 6 and 15 s stop for whoever already seals
      under the epoch.
- [ ] The lab scenario: a leave rotates the key, and the leaver cannot open what follows.

**Pinned:** the rotation traces and `call_media_key`'s bytes. **Risk:** medium (resend timing, a leave during a
rotation). **Size:** M.

## P4 — The group's relay (LP004)

- [ ] `LiveGroupRelay` in the session: `LiveSessionSpec::group` and the join order on `Admit` (calls: its rows'
      `joined_at`, K014's kept stamp), the owner rule, `{version, relay}` taken only from the owner and always
      recorded, the hand-over, the owner's retries through `RelayCandidates`, the pair-to-seat starter.
- [ ] The path's step table: a group's failed pair waits for the relay and takes the recorded move (today's two
      places in `CallDevice` and `CallHopPath` go); pair or relay as a projection of the path.
- [ ] S5e 6d in the session: the owner gone with its relay, the probe of the owner and one other member within
      `kOwnerProbeBudgetMs`, through `ILiveReach` (calls: `PeerReachCoordinator`).
- [ ] The owner's take and its tickets move into the session (`BeginTake`/`EndTake`, `TakeGroupRelay`, the parked
      notice). `CallHopPath` keeps candidates and ranking, guests and refusals, admission as `ILivePolicy` answers;
      `CallGroupRelay`, `SoftMigrateLogic` and `ExpectsInboundSfuAttach` go. `LiveRelayMove` ↔ `call_group_relay`.
- [ ] The lab scenario: the relay's owner leaves and the next takes over.

**Pinned:** the traces `hop_owner_died_with_its_relay`, `hop_group_relay_numbered_move`,
`ANewOwnersNoticeThatOvertookTheLeaveIsAppliedWhenTheLeaveLands`, `TheOwnersNoticeDuringAFailingTakeIsParked`,
`AMemberWhosePairFailedTakesTheRelayTheOwnerNamed`, `AnOwnerWhoseProbeNeverAnswersIsTakenAsGoneAtTheProbesBudget`;
the lab's C7, C8 and C10. **Risk:** high: the hottest code, left in calls on purpose by S5e (CALLS § What is left).
**Size:** L.

## P5 — Docs as built

- [ ] CALLS.md, live's docs and live-sessions' DESIGN say who holds what. The Status lines of DESIGN § Status lines.
