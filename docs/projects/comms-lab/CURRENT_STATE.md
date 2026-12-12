# The comms lab — current state

**Updated:** 2026-12-12  
**Phase:** built ([PHASES.md](PHASES.md) 1–6); the nightly informational until 2026-12-25, then soft-required before a
tag (CL001).

## Now

- C1–C14 pass in the lab's container (C14, joining in band, 2026-12-12: 10 runs ok); the version runs (C1, C7, C9, C10) run against the newest older tag's node.
- The nightly's first hosted run (2026-12-12, main at v0.17.1, against v0.17.0's node): all 63 runs ok (21 scenarios
  ×3), each scenario's three within 0.4 s and as long as on a workstation (C8 the longest, 51 s). Its log upload failed
  on the call-control inboxes' file names (an account id's ':'): the logs now go up as one archive, and the node
  writes names without it.
- The run that checked that fix (1 of each) failed C13 once: the lab read a's state after the replay was refused but
  before the first copy's signal reached the product (the counts move on the session's I/O, the signals on the
  product's thread). C13 now waits for both; 10 runs ok.
- The first runs found one bug, fixed in the same change (a relay seat lost after the session went quiet recovers as
  a seat loss), and a slow recovery, made shorter (the 6d window from the owner's last frame, a 15 s probe budget).
  Both: tools/lab/README.md § What it found.

## Owed

- The scenarios tools/lab/README.md § Next lists.
