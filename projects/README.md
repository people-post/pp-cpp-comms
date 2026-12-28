# Projects

The design projects of the comms modules (the realtime plane's, the group chat's engine and the message encryption),
moved here from the app's repo with them.
Each keeps its `README.md`, `DECISIONS.md` and `CURRENT_STATE.md`; their history before the move is in the app's repo.
The app's projects, and the ones still shared with it, stay there.

| Project | What |
|---------|------|
| [live-sessions](live-sessions/) | One live-session engine in the `live` module that calls and broadcast compose |
| [live-products](live-products/) | A product outside this repo on the engine; keys, the group's relay and in-session signals move into live (proposed) |
| [p2p-av-calls](p2p-av-calls/) | Voice-first call media on the mesh |
| [call-path-resilience](call-path-resilience/) | Calls survive link and network changes; the mobility-aware path policy |
| [media-client-layers](media-client-layers/) | Neutral reach, relay-attach, pipeline and device layers; broadcast as a sibling of calls |
| [group-chat](group-chat/) | Group chat's engine: the owner-signed roster and the changes on it, roles and presets, invites and links, the member check |
| [comms-lab](comms-lab/) | Calls on real sockets, NATs and time, and between versions: the lab in `tools/lab` |
| [membership-convergence](membership-convergence/) | Group and call members agree on who is in; a mismatch heals, nobody is dropped silently |
| [file-delivery](file-delivery/) | A chat's files through a node relay's store: reference version 2, the HTTPS copy only for who needs it, and the file ask |
| [message-categories](message-categories/) | Every system message kind declared as a Signal, Ask, Fact or Local line; tiers, ages, retries and lines derived; the node relay invite on it |
| [records-off-network](records-off-network/) | The records modules build on the ground only; their network needs are ports, bound to Amp and the mesh in binding modules (done) |
| [calls-through-live](calls-through-live/) | Calls ask the network only of `live`, in live's words; path and hop choice are the live session's (done) |
| [e2e-message-crypto](e2e-message-crypto/) | E2E for every chat tier: PSK sessions, auto-key, device-lock rekey, signed envelopes; wire in [MESSAGE_ENCRYPTION](../docs/contracts/MESSAGE_ENCRYPTION.md) |

How a call's audio stays right when the OS or the hardware takes, breaks or holds it is pp-cpp-media's project
[audio-resilience](https://github.com/people-post/pp-cpp-media/tree/main/projects/audio-resilience).

The calls' architecture: [docs/architecture/CALLS.md](../docs/architecture/CALLS.md).

What the user sees of a call (the ring on screen, the call screen and its modes, the spotlight, the phone's own call
screens) is the app's, with its own architecture doc and call-screen project, where V018, V031, V059 and V064 moved
(2026-12-09).
