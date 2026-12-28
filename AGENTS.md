# Agent guide for pp-cpp-comms

Read the [common agent guide](https://github.com/people-post/pp-specs/blob/main/agents/COMMON.md) first. This file adds
what is specific to this repository.

## What this repository is

The comms modules an app builds its messaging and calls on: `content`, `delivery`, `pricing`, `conversation`, `account`,
`live`, `messaging`, `calls`, `peer_rpc` (a protocol on a node's port and one request and one answer on it) and
`net_binding` (the records' ports bound to Amp and the mesh), whose files keep the delivery and messaging namespaces for
now, `calls_binding` (calls' own ports bound to the records) and `voice_binding` (messaging's voice on pp-cpp-media's devices). Each is `modules/<name>/` in namespace `pp::<name>` (the table in the [README](README.md)). The modules hold no storage and no words: the app owns the database and fills each module's store
ports, and its catalogs hold the text the modules name by key. Transport, reach and relays are the mesh's and Amp's;
keys, identity and the base runtime are pp-cpp-core's.

## What it builds on

All pinned in `cmake/PpPins.cmake`:

- pp-cpp-core: base, people, payment, net;
- pp-cpp-mesh and pp-cpp-amp: the mesh host, the relays; delivery's direct transport;
- pp-cpp-mesh-types, pp-cpp-crypto, pp-cpp-common: the mesh's vocabulary, keys, the runtime;
- pp-cpp-media: the devices, codecs and media engine under live, calls and `voice_binding`; its types alone with
  `PP_HEADLESS`. A change to media is made there;
- pp-specs: the shared contracts' frozen vectors, for tests;
- pp-cpp-third-party: Opus, for voice messages (left out with `PP_HEADLESS`); googletest.

No third-party code is vendored here. Each component that can reach a binary, and each fetched only to build or test,
has an entry in `third_party/UPSTREAM.json` and a section in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) (pp-specs
cpp-source-layout CS023): a component enters or changes version in the same pull request as both.

## Docs

- [README.md](README.md): the modules, what each builds on, using them from an app.
- Each module's `docs/README.md`: what it owns, its ports, its wire (`modules/conversation/docs/WIRE.md`).
- [docs/architecture/CALLS.md](docs/architecture/CALLS.md): the call domain as it holds now; read it before any call
  change.
- [docs/architecture/OWNERSHIP.md](docs/architecture/OWNERSHIP.md): this repository's list under the shared lifetime
  rules (who captures raw self through `pp::Lifetime`).
- [docs/BUILD.md](docs/BUILD.md) (options, CI, sanitizers, checks) and [docs/RELEASE.md](docs/RELEASE.md).
- `projects/`: [the list](projects/README.md); each with its `DECISIONS.md` and `CURRENT_STATE.md`.
- [tools/lab/README.md](tools/lab/README.md): the lab, real sockets and older builds.

## Build, test and checks

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build -j
ctest --test-dir build -L '^capability:<name>$'   # one module's tests
python3 scripts/check/check_module_edges.py && python3 scripts/check/check_text_keys.py
./scripts/check/check_platform_ifdefs.sh && ./scripts/check/check_owner_runners.sh
./scripts/check/check_core_cmake_copies.sh && ./scripts/check/check_common_cmake_copies.sh
./scripts/check/check_private_infra.sh --self-test && ./scripts/check/check_private_infra.sh
./scripts/check/check_format.sh                    # clang-format 23.1.5; --fix to format
python3 scripts/check/check_third_party_notices.py # pp-cpp-common's copy, unchanged
python3 scripts/check/check_log_text.py           # pp-cpp-common's copy, unchanged: ids via LogId, addresses via LogAddress
```

These checks are CI's lint job. A draft pull request builds the Linux job alone and reports `draft`; a PR marked ready
(or a draft labelled `ci-full`), a manual run (`build.yml`) and a push to `main` build every platform, the phones and
the sanitizer job, and report `required` ([docs/BUILD.md](docs/BUILD.md#ci)). `ctest -L membership-full` (the membership
bed) is the larger seeded set CI leaves out: run it when you change group-call membership.

## Rules here

- **Module edges.** A module includes only itself, the modules below it and the pinned libraries
  (`check_module_edges.py`), and of pp-cpp-media only its public surface (`check_media_interface.py`). An app may
  include a module's `types/`, `testing/` (from tests) and what its
  `interface.txt` names (`[testing]`: from tests); a change there that breaks an app is a major version.
- **Only a hub's runner posts, schedules or waits** (`check_owner_runners.sh`). A hook that may run after its owner is
  gone goes through `pp::Lifetime`, and its owner enters [the list](docs/architecture/OWNERSHIP.md) in the same pull
  request.
- **The wire holds against released apps:** envelopes, the control lane, call signalling, live sessions. A behaviour
  change on the wire gets a mixed-version run in the lab (`tools/lab/run.sh --old-node <older node>`, the scenarios in
  `VERSIONS`).
- **Calls and live code:** the golden traces (`call_live_sim_test`; `PP_UPDATE_LIVE_TRACES=1` rewrites one, and the
  rewrite is part of the review) and the lab scenarios (`tools/lab/run.sh`) go with the change.
- **MSVC Release:** a `consteval` value built with `?:` that mixes a call and a literal crashed the compiler; use plain
  returns.
- **A log line is written as if it will be sent** (pp-specs cpp-source-layout CS029, CS031): never a secret or content;
  an account, device or peer id through `pp::logging::LogId`, an address through `LogAddress` (`common/LogText.h`).
  `check_log_text.py` sees ids by their names; an id under another name (`inviter`, `guest`, a peer's key,
  `account_id`, a `*_device`) still goes through `LogId`. So does a call id, under any name (`call_id`, a live or media
  `session_id`, an audio holder): whoever holds a call's whole id can attach to its relay session.
- **Hot files** (the hubs, `MeshDeliveryOrchestrator`, the call stack): one pull request at a time; merge `main` in
  rather than rebase.
- **Releases** ride the feature pull request ([docs/RELEASE.md](docs/RELEASE.md)); pins move here first, then the tag.

## Common tasks

| Task | Where to look |
|------|---------------|
| A message's send or receive | `modules/delivery/`, `modules/messaging/hub/MeshDeliveryOrchestrator.*`, `modules/messaging/RelayReceivePipeline.*` |
| Threads, groups, membership | `modules/conversation/`, `projects/group-chat/`, `projects/membership-convergence/` |
| A call | `modules/calls/`, [docs/architecture/CALLS.md](docs/architecture/CALLS.md) |
| A live session (calls or a data-only product) | `modules/live/`, `projects/live-sessions/`, `projects/live-products/` |
| Audio devices, codecs, the media engine | [pp-cpp-media](https://github.com/people-post/pp-cpp-media) |
| A lab scenario | `tools/lab/README.md`, `projects/comms-lab/` |
| A store port an app fills | the module's `types/`, and its `testing/` conformance suite where one exists |
| Release | [docs/RELEASE.md](docs/RELEASE.md): version bump last, tag the green merge commit |
