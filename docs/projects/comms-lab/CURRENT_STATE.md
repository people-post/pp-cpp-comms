# The comms lab — current state

**Updated:** 2026-12-10  
**Phase:** built ([PHASES.md](PHASES.md) 1–6); the nightly informational until 2026-12-25, then soft-required before a
tag (CL001).

## Now

- C1–C9 pass in the lab's container; the version runs (C1, C7, C9) work, with this build standing in for the older one
  until a tag has the node (the first: the release that brings it).
- The first runs found one bug, fixed in the same change (a relay seat lost after the session went quiet recovers as
  a seat loss), and a slow recovery, made shorter (the 6d window from the owner's last frame, a 15 s probe budget).
  Both: tools/lab/README.md § What it found.

## Owed

- The nightly's first runs on a hosted runner (its timing differs from a workstation's): read them before the gate.
- The scenarios tools/lab/README.md § Next lists.
