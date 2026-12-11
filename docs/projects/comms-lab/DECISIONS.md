# The comms lab — decisions

## CL001 — Comms has its own lab, on Amp's machinery

**Date:** 2026-12-10  
**Status:** Accepted (Hongwei, 2026-12-10)

**Decision:** comms keeps a lab in `tools/lab`, as pp-cpp-amp and pp-cpp-mesh do, on Amp's machinery (namespaces,
NAT and core routers, `tc netem`, one privileged container, `summary.json`, an issue per failing scenario), which the
build fetches anyway. It checks what only real sockets, NATs, time and other versions show; the simulator and its
golden traces stay the place for the paths' logic and races. It runs every night on `main` on a hosted runner (never on
pull requests; by hand for a change to the paths, the session or the engine). It is informational for its first two
weeks, then soft-required before a tag (from 2026-12-25): a red lab before a tag is read, and the tag says why it went
anyway.

**Why:** the call path's bugs that mattered most were seen on networks, not in tests; each library already checks its
own layer on real shapes, and calls had only a consumer's lab, which mixes them with its UI.

## CL002 — The lab node is comms' call stack with no GUI; control goes through a stand-in inbox

**Date:** 2026-12-10  
**Status:** Accepted (Hongwei, 2026-12-10)

**Decision:** `pp-comms-lab-node` runs the call stack a product runs (`CallStack` and `CallUiBackend` on a `MeshHost`:
the mesh's connectivity, the media relay client, the call-media transport, the media engine), over in-memory stores,
with no audio or video devices: the engine sends silence every 40 ms as it does for a mic that gives nothing (V067),
so frames flow and are counted. Call control between nodes goes through a file inbox on the lab's shared folder, a
stand-in for a product's delivery: the lab names no relay service, and media and its control channel still go over the
mesh, from cold, as a product's do. The same binary started with `--serve` is a serving node (circuit and media
relay) that the callers take as their seed and their group calls' relay. One JSON object per line in and out, as the
other labs' nodes.

**Why:** the node checks comms as a product composes it, not a cut-down copy; an inbox keeps the public repository
free of relay deployment detail and still gives the product's shape (signalling one way, media another).

## CL003 — Scenarios are what comms does, judged by what the call shows and the frames that flow

**Date:** 2026-12-10  
**Status:** Accepted (Hongwei, 2026-12-10)

**Decision:** the scenarios are the calls behaviour a consumer's lab found worth checking that is comms' own: a call
placed and answered, through NATs, its path moving, its link lost and mended or dropped, both calling at once, a call
that becomes a group, a group's owner gone with its relay, the last one in a group call staying and another joining
again. A scenario asserts on what the call says (`state`: phase,
the media Status and the take, the path, each participant's quiet, the calls' states and end reasons) and on the
engine's frames (sent, received per publisher, the longest gap). What needs a product (push, a GUI, its devices, its
contacts) stays in the product's lab.

## CL004 — Versions meet in the lab

**Date:** 2026-12-10  
**Status:** Accepted (Hongwei, 2026-12-10)

**Decision:** a scenario marked for versions runs again with one node from this commit and the other from an older
tag (`--old-node`), each way round. The nightly builds the newest tag that has the lab node and is not this commit.
The JSON lines are the lab's contract: a command or a field is added, never renamed or removed, so every tag's node
answers every newer lab. The first tag with the node (v0.13.0: v0.12.0 went to the data track, merged just before it) is where this cover starts; compatibility with peers
released before it stays a consumer's lab's (it runs its released app against the new library).

**Why:** a behaviour change checked between versions by hand once is not checked again; the lab does it every night.
