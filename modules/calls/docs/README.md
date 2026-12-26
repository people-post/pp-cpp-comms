# calls — capability docs

Audio / video calls: the call vocabulary and its store ports, the call sounds (`call_audio`) and the session orchestration (`feature/calls`), on media's engine and devices and the live session it shares with broadcast ([live](../../live/docs/README.md): the media legs on the mesh, `domain/transport`, and the pure session logic in `lib/live` are live's). Delivery carries its signaling; it never uses messaging. It is the first capability made repo-ready: it builds and tests on its own, and its host contract — the ports an app fills — is in [the folder's README](../README.md), with how to build it standalone.

**Paths** (`modules/calls/`, included as `"calls/…"`, namespace `pp::calls`; cpp-source-layout CS006): [`calls/`](../) — the call vocabulary, control codec, stores' ports and pure logic; [`audio/`](../audio/) — the ringtone and ringback; [`hub/`](../hub/) — the sessions, the device, the call stack and the UI backend; [`testing/`](../testing/) — the stores in memory. Its targets are in [`CMakeLists.txt`](../CMakeLists.txt); its tests carry the CTest label `capability:calls`.

**Below it:** people, net, content, delivery, pricing, the conversation (its message, which carries call control and a call's line in a chat; the chats, the groups and the price of a call are asked through ports of calls' own, which [calls_binding](../../calls_binding/docs/README.md) answers), media, live and the base.

## Docs about it

- Architecture: [CALLS](../../../docs/architecture/CALLS.md)
- Transport under a call's channels: [pp-cpp-amp's docs](https://github.com/people-post/pp-cpp-amp/blob/main/README.md#docs)
- Projects: [p2p-av-calls](../../../projects/p2p-av-calls/), [call-path-resilience](../../../projects/call-path-resilience/), [media-client-layers](../../../projects/media-client-layers/)

This folder holds the capability's own docs: documentation lives with what it describes.
