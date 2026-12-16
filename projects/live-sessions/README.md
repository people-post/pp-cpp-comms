# Live sessions

<!-- Moved here from the app's repo with the comms modules, 2026-12-06; earlier history is there. -->

**Status:** Design accepted (Hongwei, 2026-12-01); LS007 (session and participants) accepted
2026-12-03. Today: [CURRENT_STATE.md](CURRENT_STATE.md)  
**Owner:** Hongwei + agents  
**Stable refs:** [CALLS.md](../../docs/architecture/CALLS.md), the `live` capability's [docs](../../modules/live/docs/README.md)

## One-line goal

One live-session engine in the `live` capability: a `LiveSession` per session (participants by role, epoch keys,
liveness, one writer of its state), its legs (a direct pair leg, a relay seat), a path manager (choice, standby,
re-anchor, migrate, reattach) and three topologies (pair, hop, tree). Calls and broadcast compose it and fill three
ports (`ILiveAdmission`, `ILiveSignals`, `ILivePolicy`). This replaces the hop and direct data paths calls holds today
(`CallHopPath`, `CallDirectPath`, about 8000 lines with their parts), and lets `live` leave the app when a second
app needs it.

## Why

- **Code quality.** The group path is one 3400-line object (`CallHopPath`, with `LiveFrameChannel`) whose data
  plane runs on three kinds of thread. Two bugs found on 2026-11-30 are of one class — a data thread holding
  something the owner replaces (a guest reattach seals with a stale key ring; the hop sender races the relay's
  teardown) — and the same file has two cleartext branches. The engine's rules (DESIGN § Threads) remove the class.
- **A second app.** Broadcast already shares live's vocabulary and seat, but each product runs its
  own attach, reattach, frames and keys. A second app needing calls-like or broadcast-like media would copy a third.
- **Earlier limits were caution, not principle** (Hongwei, 2026-11-30): "share mechanism only" (L001), "recovery stays
  with each feature" (L009), "only the data plane may split" (V057 6) and "the `Call*` names stay" (the move that made `live`).
  DECISIONS revisits each; the principles under them stay (single writer, no cleartext media, broadcast is not a big
  group call, no higher-layer vocabulary in ports).

## Scope

| In | Out |
|----|-----|
| The engine in `modules/live/hub`, its ports, events and threading rules | Invites, ringing, lifecycle, roster and guests, summaries, billing (calls) |
| Moving the mechanism of `CallHopPath`, `CallDirectPath` and their parts into it, behaviour unchanged | Tickets, programs, the ladder, tips, video levels, the viewer UI (broadcast) |
| Broadcast's attach / frames / re-attach on the engine (after the lab confirms) |
| A product outside this repo on the engine ([live-products](../live-products/), accepted 2026-12-11) | Any wire change (a neutral `live_*` family is optional and later, S7) |
| A deterministic fake-network simulator and byte pins, first | The relay's serving side (pp-cpp-mesh, a serving node) |

## Documents

| File | Purpose |
|------|---------|
| [DESIGN.md](DESIGN.md) | The target (a `LiveSession` per session and a `LiveParticipant` per remote participant, LS007 accepted 2026-12-03), threads, ports, what each of today's classes becomes, the simulator, wire, repo-readiness, risks |
| [DECISIONS.md](DECISIONS.md) | LS001–LS006 (accepted 2026-12-01), LS007 (accepted 2026-12-03), with what each supersedes or amends |
| [PHASES.md](PHASES.md) | S0–S7, one PR each, with pins, risk and size |
| [CURRENT_STATE.md](CURRENT_STATE.md) | Where it is now |

## Related

| Where | What |
|-------|------|
| [p2p-av-calls](../p2p-av-calls/) | V039, V050, V054–V057, V062, V067, V068: what the call paths do today |
| [media-client-layers](../media-client-layers/) | L001, L002, L009, L013, L015, L016: the earlier split of shared layers |
| [call-path-resilience](../call-path-resilience/) | K001–K015: the pair leg's paths, standby and re-anchor |
