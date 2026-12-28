# pp-cpp-comms

The comms modules people-post's apps build their messaging on, on top of
[pp-cpp-core](https://github.com/people-post/pp-cpp-core). They left the app's repository with their history.

| Module | Holds | Builds on |
|--------|-------|-----------|
| `content` | the file reference messages and posts carry, the content store, the attachment cipher, relay-file transfer | core |
| `delivery` | sessions, envelopes and their codecs, the control lane, the outbox, the relay's message client | content |
| `peer_rpc` | a protocol on a node's port (`PeerPort`) and one request and one answer on it (`PeerRpc`), on Amp and the mesh | delivery |
| `pricing` | what contacting someone costs, and the control families payment promises ride | delivery |
| `conversation` | the thread model and its store ports, groups' membership and its workflows | pricing |
| `account` | the account locker, contact refresh, card exchange, people search | delivery |
| `messaging` | chat: the inbox, attachments, history, voice messages, the conversations hub | conversation, account |
| `net_binding` | the records' ports bound to Amp and the mesh: transports, peer reach, the hub's records' network | messaging |

Live sessions and calls are [pp-cpp-realtime](https://github.com/people-post/pp-cpp-realtime)'s. Neither repository
builds on the other: an app that has both joins them (pp-specs programs/dependency-graph DG014). Voice messages ask for a microphone
and a speaker through ports (`messaging/voice/`), which the app answers.

Each module is `modules/<name>/`, included as `"<name>/…"`, in namespace `pp::<name>`
([pp-specs cpp-source-layout](https://github.com/people-post/pp-specs) CS001, CS006). Its folders:
`types/` (vocabulary and ports), the module root (its logic), `hub/` (what owns its runtime), `testing/` (its test
kit: in-memory stores, fakes, harnesses and conformance suites an app runs on its own stores), and its docs in
`docs/`. What an app may include is `types/`, `testing/` (from tests) and what the module's `interface.txt` names.

The modules hold no storage: the app owns the database, its schemas and encryption, and fills each module's store
ports. They name user-facing text by catalog key (`text_keys.txt`); the app's catalogs hold the words.

## Using it from an app

Add this repo at a tag to the app's pins, its `cmake/` to the module path after pp-cpp-core's, then:

```cmake
include(PpComms)
pp_comms_add_modules(net_binding) # with the modules below it
```

The records reach Amp and the mesh only through `net_binding`, which the app links (`pp_net_binding`): its mesh owner
derives `HubMeshOwner` and builds the records' network the hub takes. The modules on the mesh (delivery,
peer_rpc, messaging, net_binding) link pp-cpp-mesh and pp-cpp-amp, which pp-cpp-core no longer
adds (v3.0.0): the app adds them first, as `cmake/PpCppAmp.cmake` and `cmake/PpCppMesh.cmake` do (a serving node's
files, kept identical here; this repo's own root loads them through `cmake/PpCommsMesh.cmake`).

The modules' own tests are on only when this repo is the top-level project (`PP_COMMS_BUILD_TESTS`); in an app's
build their `testing/` kits build with the app's tests. Another project may also add this repo's root
([docs/BUILD.md](docs/BUILD.md#inside-another-project)).

## Building and testing it

See [docs/BUILD.md](docs/BUILD.md). Releases: [docs/RELEASE.md](docs/RELEASE.md).

## Docs

Each module's `docs/README.md`; who captures raw self through `pp::Lifetime`, [docs/architecture/OWNERSHIP.md](docs/architecture/OWNERSHIP.md); and the
projects, what is changing or has changed (each with its decisions and current state): [projects/](projects/README.md). Working in this repository: [AGENTS.md](AGENTS.md).

## Licence

pp's own code: [LICENSE](LICENSE). This repository carries no third-party code; what its build fetches, and whose
notices cover the rest: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
