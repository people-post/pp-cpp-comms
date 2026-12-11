# The comms lab — current state

**Updated:** 2026-12-10  
**Phase:** built ([PHASES.md](PHASES.md) 1–5); the nightly informational until 2026-12-25, then soft-required before a
tag (CL001).

## Now

- C1–C8 pass in the lab's container; the version runs (C1, C7) work, with this build standing in for the older one
  until a tag has the node (the first: the release that brings it).
- The first runs found one bug, fixed in the same change (a relay seat lost after the session went quiet recovers as
  a seat loss), and one choice to make (how long the 6d probe waits for a dead owner). Both: tools/lab/README.md
  § What it found.

## Owed

- The nightly's first runs on a hosted runner (its timing differs from a workstation's): read them before the gate.
- The scenarios tools/lab/README.md § Next lists.
