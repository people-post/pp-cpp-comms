# Calls through live — phases

Ordering only; status lives in [CURRENT_STATE.md](CURRENT_STATE.md). Design: [DESIGN.md](DESIGN.md). One project,
one branch, a commit per step; draft until done. No wire change in any phase; each runs the full ctest and the lab's
call scenarios.

## C0 — The design reviewed

- [x] The mesh side read by its owner; the design and CT001–CT007 reviewed and accepted (2026-12-23); the
      review's points written in.
- [x] The design PR approved and merged (#128, 2026-12-23).

## C1 — Live's words, additive

- [x] The three dead includes off `[calls]` (`amp/link/Types.h` and `MediaRelayTypes.h` in CallHopRelayDeps.h,
      `PeerReachCoordinator.h` in CallSessionEvents.h).
- [x] `LiveClock` and live's manual clock; `LiveRelayQuote` (no longer an alias), `LivePeerCaps`, `LivePunchSignal`,
      `LiveRelayHint`, `LiveNetworkChange`; the sender instance from live (`LiveRelayCandidate` waits for C2:
      CURRENT_STATE § What C1 changed).
- [x] `LivePairPath` able to own its reach and take a call's intent (`LivePairReach.h`: the case, the intent, the
      link; `Start` with an intent, `Reach`, `CancelReach`); the relay path able to build its own attach request
      (`ILiveRelayPathHost::SeatAsk`). Both beside today's entry points; nothing moves yet.

## C2 — The moves

- [x] The hop service into live: `LiveHopService`, `LiveHopRanking`, `LiveHopPlanning`, `LiveHopPlan` and
      `LiveRelayCaps` (were `CallHop*` and `PeerCapsLogic`), the relay deps (`LiveHopRelayDeps`), the hop words
      (`LiveHopTypes.h`); their tests with them. Planning reads a call's planned hop through a port.
- [x] The hop pick's walk into live (`LiveHopPick`: the ranking for an ask, the register, the circuit reach, the
      skips, each attach asked of the product, the stale stop); calls say who picks and when, their words, the record.
- [x] The attach half of `CallHopPath` into live (`LiveRelayPath::BeginAttach`: one take at a time;
      `TakeAttached`: the key, the take, the dial ended on a failure); calls react to how it began.
- [x] `PeerMediaRelayCaps` into live (`LiveDevice::NotePeerCaps`).
- [x] `CallDirectPath`'s reach requests and link kind: through the pair path in live's words (a case and an intent;
      `LivePairLink`).
- [x] The rest of the pair's reach into live: `LivePairPath` owns the coordinator and is the only one to call it (the
      punch, the dial key, forget and release, the seed park's outcome), over `LivePairReachDeps`; the group probes'
      reach is `LivePeerProbe`; the 1:1 path's sender instance is live's. `LiveMeshNetwork` makes the deps.
- [x] Calls give their seat by `SeatAsk`; `ILiveRelayPathHost::SeatRequest` goes.
- [x] The relays leave the product's port (`ILivePolicy::RelayCandidates`, the `LiveRelayCandidate` alias): the pick
      reads live's ranking; an ask names a hop to avoid.
- [x] The punch exchange and the relay hint into live (`LiveReachSignaling`), with calls as their carrier (CT004).
- [ ] `LiveMeshNetwork`: what `CallMediaPlane`, `CallMeshGlue`, the deps headers, the connectivity hooks, the
      disclosure answer, our addresses and `LocalNetworkReaction` do today. `CallStackDeps` takes it. Its make refuses
      a second binding of one connectivity in every build, and a make without the app's relay-chosen function;
      `Close()` unbinds both hooks and drops what the binding learned; tests for the refusals, the teardown (in the
      sanitizer job), a remake for the next profile, a call on a closed binding, and the network change's order and
      its no-decision case (DESIGN § Where the mesh is wired).
- [x] `LiveInvitePolicy` (CT006) in conversation/types with its name functions and their test; messaging's preference
      and calls take it together (beside the mesh's word, deprecated: CURRENT_STATE § What C2 changed).

## C3 — The check

- [ ] `[calls]` empty and removed; the checker's header says so.
- [ ] `MediaChannel.h` allowed by name; calls' and media's entries for it off `[mesh-types]`; calls' other
      `[mesh-types]` entries, and messaging's `HubPolicyPrefs.h` entry, gone with their code.
- [ ] Calls' tests on live's kit; `live_timing_pins_test` in live.

## C4 — The app's surface

- [ ] Each changed member (DESIGN § The app's surface) deprecated by doc comment, naming its replacement, in one
      release; the app told what to move, and in what pin order.
- [ ] The removal in a later release, once the app's pin has moved. Before either release is tagged, the app's
      `main` is built against the candidate (a removal can break a read the grep missed).
