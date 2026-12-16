# Live products — phases

Ordering only; status lives in [CURRENT_STATE.md](CURRENT_STATE.md). One PR each. The gate for every step (LP005):
the golden traces (`modules/calls/hub/tests/live_traces`) unchanged or each difference explained, the comms lab's
C1–C10 green (from P2, C11–C13 too; from joining in band, C14; from a host's own relay, C15), and a mixed-version call with the released apps. Each PR checks the open PRs for version bumps
before taking one.

## P1 — The surface and the host (LP001)

- [x] `LiveHost`: the engine its sessions take, the device's live side (lent, or its own), the pair transport on the
      mesh's live paths, and the doorway's routing; of `CallMediaPlane` only the transport moved (the 1:1 path's and the
      relay's inputs stay calls'). `CallStack` builds on it. As built (2026-12-11): the engine is **lent**, not owned —
      live builds headless (LS005), so the media engine stays the product's to build; a product that lends none gets
      `LiveNoMediaEngine` (data only: no capture, no playout, no devices). The device is lent per `UseDevice` and let
      go by `ReleaseDevice`, as the stack's sessions are built and reset.
- [x] The doorway routes a hello by session id to the product that registered it. As built: a product registers the
      **namespace** its ids carry (calls: `call:`), not each session — calls' answers stay exactly as they were (a call
      admitted before its media still answers), and released apps' ids carry `call:` too. A namespace that is, starts
      or is started by a registered one is refused; a hello in no registered namespace is refused as a session not
      open.
- [x] `modules/live/interface.txt` gains the session, its participants, view, events, ports, signals, ids and the data
      track's types (`[app]`), and `LiveHost` and `LiveNoMediaEngine` (`[composition]`); `docs/BUILD.md` § Live alone.
- [x] A test outside calls (`live_host_test`): the doorway's routing and refusals; two members of a data-only product,
      each on a host with no media engine, exchange a message through their seats on the simulator's relay. Found
      while writing it: a first commit of a seat now sets the publisher stream from the host when the product has not
      (as a reattach did); taking a seat still asks the product's `ILiveRelayPathHost`, which is not public — P2's
      in-band sessions take the seat their product names without it.

**Pinned:** every golden trace (unchanged); the doorway's refusals. **Risk:** medium (the plane's split, the doorway's
routing). **Size:** M.

## P2 — Signals inside the session (LP002)

- [x] `LiveInBand` on data channel 15: the codec, the sender's signature over the session id and the signal's
      number checked against its admitted identity key, numbers that only go up, owner-only signals taken only from
      the owner, a second key for an admitted id refused, addressed signals, inbound to `OnSignal`. Pins for its
      bytes, and each kind's largest body within 728 bytes. As built (2026-12-11): a product starts it with
      `LiveSession::StartInBand` (the seat and key its link names, its device key), and `LiveInBand` is also the relay
      path's host for that seat; a signal's number is at least the wall clock's seconds, so a restarted device goes
      on above the last; the session's own work comes back to the product as `live_event::Work` for `Run`, and a
      trouble or caps as `live_event::Signal`; a refusal waits for P4's owner (none taken before). Members are the
      ones the link names: joining in band waits for the relay's publisher announcements (LP002 amended), after which
      the session subscribes announced streams and repairs its signal channel from sequence 1.
- [x] A lab node without calls (`tools/lab`, `--live`): a `LiveHost`, a session on the relay seat its `live` command
      names, in-band signals, data on a channel. C11 (three nodes: data and signals, to all and to one), C12 (a forged
      signal, behind symmetric NATs), C13 (a replay).
- [x] Joining in band (LP002 amended 2026-12-12; DESIGN § Joining in band), built 2026-12-12: the seat asks for the
      session's publishers; an announced stream no admitted participant publishes is heard on channel 15 alone, from
      sequence 1 (repaired); identity key then a signed join ask, both ways, once per batch of publisher events;
      `live_event::JoinAsked`, `AdmitJoiner`, `RefuseJoiner` (signed, addressed, the id refused for the session),
      `live_event::JoinRefused`. Codec pins for kinds 6–8; the simulator's relay announces publishers and passes
      repairs as the mesh's does. C14 (a newcomer admitted by one, refused by another).
- [x] Who is still knocking (2026-12-12): `LiveSession::UnaskedJoiners()`; no introduction before the seat is live; a
      simultaneous-join test (a host and two newcomers starting at once).
- [x] Heard while idle (2026-12-12; DESIGN § Heard while idle): a liveness window of 0 is off; fresh data frames say
      their sender is there (relay and pair); a session that sent nothing for `LiveKeepaliveMs` sends an empty message
      on channel 15. Tests: the windows (`live_liveness_windows_test`), an idle member heard on the simulator's relay.
- [x] A host's own relay (2026-12-12; DESIGN § Joining in band): a link naming a member's own relay seats that member
      there locally, told who publishes (`LiveRelaySeat::AttachLocal`); the simulator's own relay tells a local seat
      who publishes as the mesh's does. A simulator test and C15 (a host serving its own relay, no relay outside).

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
