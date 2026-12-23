# Calls through live

The calls module stops including Amp and the mesh. What a call needs of the network (a path to a peer, a hop for a
group, the punch and relay hints its signalling carries) it asks of `live` in live's words. Choosing a path, a hop and
a relay is the live session's job; calls keeps who is in a call, its signalling, its key and when it starts and ends.

It is step 2 of the dependency graph (pp-specs `programs/dependency-graph`, DG005): calls depend on records, the live
session and media; only the live session sits on reach. Step 1 ([records-off-network](../records-off-network/)) left
calls on a list that only shrinks, `[calls]` in `scripts/check/network_includes.txt`. This project empties and closes
it.

| File | What |
|------|------|
| [DESIGN.md](DESIGN.md) | The rule, the inventory (measured at v0.58.0), live's words, what moves, the check, the app's surface, what step 3 inherits |
| [DECISIONS.md](DECISIONS.md) | CT001–CT007 (proposed) |
| [PHASES.md](PHASES.md) | Live's words, the moves, the check, the app's surface; one branch |
| [CURRENT_STATE.md](CURRENT_STATE.md) | Where it stands |

Modules: `calls`, `live`, `media` (its one vocabulary include), and `conversation` and `messaging` for the one
preference both read (CT006). Out of scope: the mesh's live half joining comms' `live` (step 3), the identity step, any
change to the wire or to stored data.
