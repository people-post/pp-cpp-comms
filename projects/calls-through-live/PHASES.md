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
- [x] `LiveMeshNetwork` (hub/LiveMeshNetwork.h): what `CallMediaPlane`, the connectivity's hooks, the disclosure
      answer, our addresses and the network change did in calls. `CallStackDeps::network` lends it. Its make refuses a
      second binding of one connectivity in every build, and one without its owner's relay-chosen function; `Close()`
      undoes both hooks and waits out a running one. Tests: the refusals, the teardown (it runs in the sanitizer job),
      a remake for the next profile, a closed binding, the network change with and without the mesh's decision, and a
      stack that lets a lent binding go. The old fields of `CallStackDeps` work until C4's removal, as a binding the
      stack makes itself.
- [x] The mesh's words that reached calls through live's headers (found in review): live's hub and calls take `LiveClock`
      (Amp's clock stays in live's transport and its mesh binding); the relay client, the dial registry and the ranked
      candidates that `CallHopPath` read are questions of live's relay path (`Health`, `OnRelayChanged`), hop service
      (`CanTakeHops`, `HostsHop`, `MayHostHop`, `OwnHopId`, `SeatPorts`) and ranking (`DialableHopIds`, `CanReach`,
      `OnOurLan`), with hops named by peer id.
- [x] `LiveInvitePolicy` (CT006) in conversation/types with its name functions and their test; messaging's preference
      and calls take it together (beside the mesh's word, deprecated: CURRENT_STATE § What C2 changed).

## C3 — The check

- [x] `[calls]` empty and removed; the checker's header says so.
- [x] `MediaChannel.h` allowed by name for media and calls (`SHARED_WORDS` in check_module_edges.py); its entries off
      `[mesh-types]`.
- [x] Calls' other `[mesh-types]` entries (`AddressDisclosure.h` in `CallTypes.h` and `CallStack.h`) and messaging's
      `HubPolicyPrefs.h` entry are gone. Calls' only mesh include is `MediaChannel.h`.
- [x] Calls' tests on live's kit: the shared hop, the scripted relay client, sealed frames, a member's seat, the seeds
      and the bare mesh are in live/testing; the paths' timing pins are live's
      (live/transport/tests/live_path_timing_pins_test.cpp), calls' own stay in calls. Calls' dial registry fakes stay:
      each scripts its own suite's links.

## C4 — The app's surface

- [x] Each changed member deprecated by doc comment, naming its replacement; what an app moves is in CURRENT_STATE.
- [x] The release with both ways, once an app's `main` has built against its candidate (v0.59.0; v0.59.1 completes it).
- [x] The removal in a later release (v0.60.0), once the app's pin has moved, with the same build before its tag (a
      removal can break a read the grep missed).
