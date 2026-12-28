# Projects

The design projects of the comms modules (the group chat's engine and the message encryption among them),
moved here from the app's repo with them.
Each keeps its `README.md`, `DECISIONS.md` and `CURRENT_STATE.md`; their history before the move is in the app's repo.
The app's projects, and the ones still shared with it, stay there.

| Project | What |
|---------|------|
| [group-chat](group-chat/) | Group chat's engine: the owner-signed roster and the changes on it, roles and presets, invites and links, the member check |
| [file-delivery](file-delivery/) | A chat's files through a node relay's store: reference version 2, the HTTPS copy only for who needs it, and the file ask |
| [message-categories](message-categories/) | Every system message kind declared as a Signal, Ask, Fact or Local line; tiers, ages, retries and lines derived; the node relay invite on it |
| [records-off-network](records-off-network/) | The records modules build on the ground only; their network needs are ports, bound to Amp and the mesh in binding modules (done) |
| [e2e-message-crypto](e2e-message-crypto/) | E2E for every chat tier: PSK sessions, auto-key, device-lock rekey, signed envelopes; wire in [MESSAGE_ENCRYPTION](../docs/contracts/MESSAGE_ENCRYPTION.md) |

The projects of live sessions and calls are [pp-cpp-realtime](https://github.com/people-post/pp-cpp-realtime/tree/main/projects)'s.
