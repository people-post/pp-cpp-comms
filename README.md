# pp-cpp-comms

The comms modules people-post's apps build their messaging and calls on, on top of
[pp-cpp-core](https://github.com/people-post/pp-cpp-core). They left [pp-dude](https://github.com/people-post/pp-dude)
with their history ([capability-repos CR030](https://github.com/people-post/pp-dude/blob/main/projects/capability-repos/DECISIONS.md#cr030--pp-cpp-comms-what-to-do-before-the-cut)).

| Module | Holds | Builds on |
|--------|-------|-----------|
| `content` | the file reference messages and posts carry, the content store, the attachment cipher, relay-file transfer | core |
| `delivery` | sessions, envelopes and their codecs, the control lane, the outbox, the relay's message client | content |
| `pricing` | what contacting someone costs, and the control families payment promises ride | delivery |
| `conversation` | the thread model and its store ports, groups' membership and its workflows | pricing |
| `account` | the account locker, contact refresh, card exchange, people search | delivery |
| `media` | devices, hardware codecs and the media engine | core's base |
| `live` | the live plane's media session calls and broadcast share: a call's session on the mesh's live paths, the live-session engine | media |
| `messaging` | chat: the inbox, attachments, history, voice messages, the conversations hub | conversation, account, media |
| `calls` | 1:1 and group calls: vocabulary, stores, the call stack | conversation, live |

Each module is `modules/<name>/`, included as `"<name>/…"`, in namespace `pp::<name>`
([pp-specs cpp-source-layout](https://github.com/people-post/pp-specs) CS001, CS006). Its folders:
`types/` (vocabulary and ports), the module root (its logic), `hub/` (what owns its runtime), `testing/` (its test
kit: in-memory stores, fakes, harnesses and conformance suites an app runs on its own stores), and its docs in
`docs/`. What an app may include is `types/`, `testing/` (from tests) and what the module's `interface.txt` names.

The modules hold no storage: the app owns the database, its schemas and encryption, and fills each module's store
ports (CR024). They name user-facing text by catalog key (`text_keys.txt`); the app's catalogs hold the words (CR015).

## Using it from an app

Add this repo at a tag to the app's pins, its `cmake/` to the module path after pp-cpp-core's, then:

```cmake
include(PpComms)
pp_comms_add_modules(messaging calls) # each with the modules below it
```

The modules on the mesh (delivery, live, messaging, calls) link pp-cpp-mesh and pp-cpp-amp, which pp-cpp-core no longer
adds (v3.0.0): the app adds them first, as `cmake/PpCppAmp.cmake` and `cmake/PpCppMesh.cmake` do (pp-node's files,
kept identical here; this repo's own root loads them through `cmake/PpCommsMesh.cmake`).

The modules' own tests stay off in an app's build (`PP_COMMS_TESTS`); their `testing/` kits build with the app's tests.

## Building and testing it

See [docs/BUILD.md](docs/BUILD.md). Releases: [docs/RELEASE.md](docs/RELEASE.md).

## Docs

Each module's `docs/README.md`; the calls' architecture, [docs/architecture/CALLS.md](docs/architecture/CALLS.md); and
the realtime plane's design projects (live sessions, call media, path resilience, media layers, audio resilience):
[docs/projects/](docs/projects/README.md).
