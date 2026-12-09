# Projects

The design projects of the comms modules' realtime plane, moved from pp-dude with them
([capability-repos CR030](https://github.com/people-post/pp-dude/blob/main/projects/capability-repos/DECISIONS.md#cr030--pp-cpp-comms-what-to-do-before-the-cut)).
Each keeps its `README.md`, `DECISIONS.md` and `CURRENT_STATE.md`; their history before the move is pp-dude's. The
app's projects, and the ones still shared with it, stay in [pp-dude's projects](https://github.com/people-post/pp-dude/blob/main/projects/README.md).

| Project | What |
|---------|------|
| [live-sessions](live-sessions/) | One live-session engine in the `live` module that calls and broadcast compose |
| [p2p-av-calls](p2p-av-calls/) | Voice-first call media on the mesh |
| [call-path-resilience](call-path-resilience/) | Calls survive link and network changes; the mobility-aware path policy |
| [media-client-layers](media-client-layers/) | Neutral reach, relay-attach, pipeline and device layers; broadcast as a sibling of calls |
| [audio-resilience](audio-resilience/) | The class of OS and hardware audio failures, against five invariants |

The calls' architecture: [docs/architecture/CALLS.md](../architecture/CALLS.md).

What the user sees of a call (the ring on screen, the call screen and its modes, the spotlight, the phone's own call
screens) is the app's: pp-dude's [docs/architecture/CALLS.md](https://github.com/people-post/pp-dude/blob/main/docs/architecture/CALLS.md)
and its [call-screen project](https://github.com/people-post/pp-dude/blob/main/projects/call-screen/README.md), where V018, V031,
V059 and V064 moved (2026-12-09, capability-repos CR025).
