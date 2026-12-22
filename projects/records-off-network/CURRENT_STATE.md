# Records off the network — current state

**Updated:** 2026-12-22
**Phase:** R0, the design: proposed, for review before any code.

Ordering: [PHASES.md](PHASES.md). Why: [DECISIONS.md](DECISIONS.md).

## Now

1. **R0 — the design.** The inventory is measured at v0.50.0 (`6cde44f5`): 31 non-test records files include Amp or
   the mesh (account 4, delivery 14, messaging 13), and 12 test files (delivery 11, messaging 1). The ports, the
   module and the check are in [DESIGN](DESIGN.md). Revised after review: the three points where the design differs
   from the first rulings are accepted (RO003 with its reason rule); `PeerReach` says what records know (a direct
   chat opened, a message exchanged) and has no devices call.

2. **The app's side.** RO004, RO005 and phase R4 went to the app's owner for a consumer check. Answer: no objection.
   - The app's reads of the network's status (`Reachability`, `RunReachabilityProbe`, `TryUpnpPortMapping`,
     `LastMeshError`, `LinkCount`) already go to its mesh owner's overrides, which the hub only forwards; they switch
     to the mesh owner directly.
   - `PeerLinkPhase` touches one mapper in the app; `PeerPort` / `PeerRpc` from `net_binding` are three includes.
   - Window: one small pins-and-move change in the app's first batch after R4's deprecating release is tagged
     (usually within a day or two); the removal release follows the batch after that.
