# The comms lab

**Status:** Accepted (Hongwei, 2026-12-10); built in one go: [PHASES.md](PHASES.md)  
**Owner:** Hongwei + agents  
**Stable refs:** [tools/lab/README.md](../../../tools/lab/README.md) (how to run it, the scenarios), pp-cpp-amp's and
pp-cpp-mesh's `tools/lab` (the machinery it runs on)

## One-line goal

Calls on real sockets, real NATs and real time, and between this build and older ones: a lab node that is comms'
call stack with no GUI, scenarios that place, answer, break and mend calls in network namespaces, and a nightly run
that opens an issue per failing scenario.

## Why

- **What the simulator cannot show.** The fake-network simulator and its golden traces (live-sessions S2) hold the
  paths' logic and races on one clock. They do not show real Amp links, real NAT mappings, the mesh's own timers or the
  media engine's threads: what a call does on a network is only seen on one.
- **Compatibility.** Comms keeps the wire with released peers, and its behaviour changes (live-sessions LS009) are each
  checked in a call between versions first. Until now that was done by hand; the lab runs a scenario with one node
  built from this commit and another from an older tag.
- **Each library checks its own.** Amp's lab checks sockets and NATs, the mesh's reach, punch, relay and the live
  paths. Calls, the live session and the media engine are comms': the call scenarios belong here, and a consumer's lab
  keeps what only it has (its UI, push, its devices).

Decisions: [DECISIONS.md](DECISIONS.md) (CL001–CL004). Steps: [PHASES.md](PHASES.md).
