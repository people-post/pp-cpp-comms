# Records off the network

The records modules (content, conversation, delivery, messaging, account) build on the ground only (pp-cpp-core's
runtime, crypto and identity) and never on Amp or the mesh. What they need done on the network they name as their own
ports, in their own words; one module, `net_binding`, binds those ports to Amp and the mesh, and the product wires it.

It is step 1 of the dependency graph the project agreed on (2026-12-22): a unit depends on another only when its job is
stated in the other's words; where it only needs something done, it names its own port and the product binds it.

| File | What |
|------|------|
| [DESIGN.md](DESIGN.md) | The rule, the inventory (measured), the ports, `net_binding`, the check |
| [DECISIONS.md](DECISIONS.md) | RO001–RO006 (proposed) |
| [PHASES.md](PHASES.md) | Ports, moves, the check, the app's surface; one branch |
| [CURRENT_STATE.md](CURRENT_STATE.md) | Where it stands |

Modules: `delivery`, `messaging`, `account` (and `content`, `conversation`, `pricing`, which already include neither),
the new `net_binding`. Out of scope: calls and live (step 2), anything across repos (step 3).
