# The comms lab — phases

Built in one go (Hongwei, 2026-12-10: "let's do it all together"), on `feat/comms-lab`.

- [x] **1. The node.** `pp-comms-lab-node` (CL002): the call stack on a `MeshHost`, in-memory stores, no devices; call
      control through a file inbox; `--serve` for a serving node; the JSON lines of tools/lab/README.md. Built with
      `PP_COMMS_BUILD_LAB` (and `PP_BUILD_TESTS`, for the stores). It exits at once after its orderly stop: static
      destructors after a call waited on threads nothing joins (20 s on a serving node).
- [x] **2. The scenarios** (CL003): C1–C8 on Amp's machinery (`lab.py`, `run.sh`, comms' container layer). All pass
      locally, three runs each.
- [x] **3. Versions** (CL004): `--old-node`; C1 and C7 again with devices on the older build, each way round. Checked
      with this build standing in for the older one; real cover starts at the first tag with the node.
- [x] **4. The nightly** (CL001): `.github/workflows/lab-nightly.yml` — the node and the newest older tag's node,
      every scenario three times, an issue per failing scenario. Informational until 2026-12-25.
- [x] **5. What the first runs found**, fixed or written down (tools/lab/README.md § What it found): a relay seat lost
      after the session went quiet now recovers as a seat loss (`DecidePathStep`, with its table rows), so a group
      whose owner died with its relay moves to another one.

**Next:** the scenarios README § Next lists; the probe's timeout (C8 takes 80–106 s to recover), if Hongwei wants it
shorter.
