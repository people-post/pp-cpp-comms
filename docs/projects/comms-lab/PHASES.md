# The comms lab — phases

Built in one go (Hongwei, 2026-12-10: "let's do it all together"), on `feat/comms-lab`.

- [x] **1. The node.** `pp-comms-lab-node` (CL002): the call stack on a `MeshHost`, in-memory stores, no devices; call
      control through a file inbox; `--serve` for a serving node; the JSON lines of tools/lab/README.md. Built with
      `PP_COMMS_BUILD_LAB` (and `PP_BUILD_TESTS`, for the stores). It exits at once after its orderly stop: static
      destructors after a call waited on threads nothing joins (20 s on a serving node).
- [x] **2. The scenarios** (CL003): C1–C9 on Amp's machinery (`lab.py`, `run.sh`, comms' container layer). All pass
      locally, three runs each.
- [x] **3. Versions** (CL004): `--old-node`; C1, C7 and C9 again with devices on the older build, each way round. Checked
      with this build standing in for the older one; real cover starts at the first tag with the node.
- [x] **4. The nightly** (CL001): `.github/workflows/lab-nightly.yml` — the node and the newest older tag's node,
      every scenario three times, an issue per failing scenario. Informational until 2026-12-25.
- [x] **5. What the first runs found**, fixed or written down (tools/lab/README.md § What it found): a relay seat lost
      after the session went quiet now recovers as a seat loss (`DecidePathStep`, with its table rows), so a group
      whose owner died with its relay moves to another one; and that move is faster (Hongwei: shorter): the gone
      window counts from the owner's last frame and the probe has a 15 s budget, 48–51 s from 80–106 s.
- [x] **6. The last one in stays** (C9, Hongwei's note): a group call two of three left goes on for the last one
      (V053's wait), and one who left joins it again.

**Next:** the scenarios tools/lab/README.md § Next lists.
