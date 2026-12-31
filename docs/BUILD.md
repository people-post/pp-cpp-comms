# Building pp-cpp-comms

<!-- Moved here from the app's repo with the comms modules, 2026-12-06; earlier history is there. -->

As the top-level project, the root builds the eight modules, pp-cpp-core's capabilities below them, and the modules'
tests (core's own tests run in core's CI):

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -j
```

| Option | Default | |
|--------|---------|---|
| `PP_CAPABILITIES` | `net_binding` (all eight) | the modules to build, each with what is below it (`-DPP_CAPABILITIES=conversation`) |
| `PP_HEADLESS` | `OFF` | `ON` builds the modules' vocabulary alone (`types/` of content, delivery and conversation): no Opus |
| `PP_COMMS_BUILD_TESTS` | `ON` as the top-level project, `OFF` inside another | the tests and the `testing/` kits (`OFF` on iOS and Android); `PP_BUILD_TESTS` and `PP_COMMS_TESTS`, the old names, are no longer read |
| `PP_COMMS_WARNINGS_AS_ERRORS` | the build's `PP_WARNINGS_AS_ERRORS` when set, else on only as the top-level project | `-Werror` / `/WX` on this repo's targets |
| `PP_COMPILER_CACHE` | `OFF` | ccache / sccache when found (top level only) |

`ctest -L '^capability:<name>$'` runs one module's tests; `cmake --build build --target pp_capability_<name>_tests`
builds them.

Windows builds need nasm (pp-cpp-crypto's BoringSSL). iOS and Android build the libraries (`-DCMAKE_SYSTEM_NAME=iOS`, or
the NDK's toolchain file) with `-DPP_COMMS_BUILD_TESTS=OFF`: see `.github/workflows/build.yml`.

## Inside another project

Add the repository's root, at a release tag (pp-specs
[cpp-source-layout § 8](https://github.com/people-post/pp-specs/blob/main/programs/cpp-source-layout/README.md)):

```cmake
set(PP_CAPABILITIES conversation)   # the modules it needs, each with what is below it (default: all)
include(FetchContent)
FetchContent_Declare(pp_cpp_comms
  GIT_REPOSITORY https://github.com/people-post/pp-cpp-comms.git
  GIT_TAG v0.106.1)
FetchContent_MakeAvailable(pp_cpp_comms)   # or add_subdirectory(<checkout>), or pp_pin + pp_pin_make_available
target_link_libraries(your_target PRIVATE pp_conversation)
```

An app that already builds pp-cpp-core's capabilities may instead include `cmake/PpComms.cmake` and call
`pp_comms_add_modules(<names>)`, which builds the same targets.

What it needs and what it reads:

- **CMake** 3.24 or newer.
- **Languages:** C and C++ (`project()` must enable both); on Windows also the assembler languages pp-cpp-crypto's
  BoringSSL needs (`ASM_NASM`; see pp-cpp-crypto's docs/BUILD.md); on Apple, Objective-C++ (`OBJCXX`) for
  messaging's voice messages, enabled by the build's own root `project()`. **C++20**.
- **The libraries below it:** pp-cpp-common, pp-cpp-crypto, pp-cpp-mesh-types, pp-cpp-amp, pp-cpp-mesh, pp-cpp-core,
  and with `messaging` pp-cpp-third-party (its Opus, from v1.3.0). A build that pinned one first (`pp_pin`) keeps its
  tag; `pp_pins_from(pp-cpp-comms)` takes this repository's whole set, the one its CI tested (CS017); otherwise its pins ([`cmake/PpPins.cmake`](../cmake/PpPins.cmake)) are fetched.
- **Shared libraries:** a googletest (`GTest::gtest`), zlib (`ZLIB::ZLIB`) or Opus (`Opus::opus`) the build already has
  is used as it is, so define them where this repository can see them (at the root, or `IMPORTED GLOBAL`). Opus comes
  in only with `messaging`, for voice messages.
- **Windows:** its targets carry `NOMINMAX` and build with `/utf-8`. It does not choose the MSVC runtime library or
  `_WIN32_WINNT`: the consumer's settings apply (pp's own builds use `/MD` and `0x0601`).
- **Options:** `PP_CAPABILITIES`, `PP_HEADLESS`, `PP_COMMS_BUILD_TESTS` (off inside another project),
  `PP_COMMS_WARNINGS_AS_ERRORS`, and the pins' variables (`PP_CPP_<NAME>_GIT_TAG`, `PP_CPP_<NAME>_SOURCE_DIR`,
  `PP_SIBLINGS_DIR`).
- Its CMake, and pp-cpp-core's root module it builds the capabilities with, set no cache value of anyone else's,
  force none, and add no directory-wide definitions.

CI's `consumer` job builds and runs [`cmake/consumers/records`](../cmake/consumers/records/CMakeLists.txt), a product
that uses `conversation` and defines its own googletest and zlib first, and configures it again with this repository's
tests on.

## Pins and sibling builds

The libraries it builds on are pinned in [`cmake/PpPins.cmake`](../cmake/PpPins.cmake), one tag each.
`-D<PREFIX>_GIT_TAG=…` overrides one tag, `-D<PREFIX>_SOURCE_DIR=…` builds one library from a checkout, and
`-DPP_SIBLINGS_DIR=..` builds every one from checkouts beside this one. In one configure the first pin of a library
wins, so an app's own pins keep their tags. [`cmake/PpFetchPin.cmake`](../cmake/PpFetchPin.cmake) is a byte-for-byte
copy of pp-cpp-common's, the canonical one, at the pinned tag (`scripts/check/check_common_cmake_copies.sh`);
`cmake/CompilerCache.cmake` and `HostCores.cmake` are copies of pp-cpp-core's at its pin (the root loads them before
fetching it; `scripts/check/check_core_cmake_copies.sh`). A change to a copy goes to its owner first. pp-cpp-core adds
neither pp-cpp-amp nor pp-cpp-mesh since v3.0.0: `cmake/PpCommsMesh.cmake` adds them for the modules on the mesh
(delivery, peer_rpc, messaging, net_binding), through `cmake/PpCppAmp.cmake` and `cmake/PpCppMesh.cmake`. They are this repo's
own; when another build adds this one, that build's own modules come first on its module path and are the ones loaded.

## CI

`.github/workflows/build.yml`'s `changes` job plans the run:

| Change | Plan | Builds | Last check |
|--------|------|--------|------------|
| Docs only (`*.md`, `docs/`, `projects/`, `LICENSE`) | none | nothing (lint runs) | `draft` on a draft PR, else `required` |
| A draft PR | draft | Linux (Release), the full run's Linux job unchanged | `draft` |
| A PR marked ready, a draft labelled `ci-full`, a push to main, a tag, a manual run | full | Linux (and headless), macOS, Windows, iOS, Android, the sanitizers, the fuzz targets, the consumer | `required` |

A draft's run is the quick check while the work goes on; marking it ready runs again, and that full run is the one
branch protection reads (`required`, which a draft plan never reports). `ci-full` takes effect from the draft's next
push (a manual run, `gh workflow run build.yml --ref <branch>`, is the one-off form). The last job checks the run
against its plan: each planned job passed, each unplanned one was skipped; a planned job skipped fails it. The
`sanitizers` job runs the same ctest on Linux under ASan, UBSan and LSan ([Sanitizer builds](#sanitizer-builds)), the
`fuzz` job the fuzz targets ([Fuzz targets](#fuzz-targets)).
Pushes to main save the compiler caches every later run restores.

A pull request's test steps leave out the tests of the modules that nothing it changes can reach, by the table in
`cmake/PpComms.cmake` (`scripts/check/tests_left_out.py`); every job still builds everything. A change outside
`modules/` (a pin, the build, a script) leaves out nothing, nor does the label `ci-full`, a push to main, a tag or a
manual run.

## Sanitizer builds

`-DPP_SANITIZE=address,undefined` (any `-fsanitize=` list; GCC or Clang) instruments this repo's own build and every
library it fetches (`cmake/Sanitizers.cmake`); inside another project the sanitizers are that project's. UB stops the
test that hit it. As CI's `sanitizers` job:

```sh
cmake -S . -B build-san -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ -DPP_SANITIZE=address,undefined
cmake --build build-san
ASAN_OPTIONS=detect_leaks=1 ctest --test-dir build-san -j --timeout 900
```

`cmake/sanitizer-ignorelist.txt` (Clang) lists code outside this repo whose reports are its owner's, each with the pin
that drops it. A report in this repo's own code is fixed, not listed.

## Fuzz targets

A decoder of bytes someone else wrote has a fuzz target beside its tests (pp-specs cpp-source-layout CS027), made by
`pp_comms_add_fuzz_target()` (`cmake/PpCommsModule.cmake`): the target `pp_comms_fuzz_<kind>`, its source
`tests/fuzz/<kind>_fuzz.cpp`, its seeds `tests/fuzz/<kind>/`. It calls the decoder as its caller does; what is read is
written again and must read as the same. In CI's `fuzz` job each runs its seeds and then a fixed number of inputs from a
fixed seed; in every other build it replays its seeds as a test. An input that found a fault stays as a seed, named for
what it found.

```sh
cmake -S . -B build-fuzz -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_C_FLAGS=-fsanitize=fuzzer-no-link -DCMAKE_CXX_FLAGS=-fsanitize=fuzzer-no-link \
  -DPP_FUZZ=ON -DPP_SANITIZE=address,undefined
cmake --build build-fuzz --target pp_fuzz_targets
ctest --test-dir build-fuzz -L fuzz --output-on-failure
```

`PP_FUZZ_SEARCH_SECONDS=<n>` for that `ctest` searches n seconds from a new seed instead.

| Target | Decodes | Who can send it |
|--------|---------|-----------------|
| `relay_envelope` (delivery) | a message's envelope (`ParseRelayEnvelope`) | anyone |
| `peer_request` (delivery) | an ask for a page of history or a file (`ChatHistoryRequestFromJson`, `ChatBlobRequestFromJson`) | anyone |
| `chat_history_answer` (delivery) | a page of history and a relay's records in it (`ChatHistoryResponseFromJson`) | a peer, a relay |
| `chat_payload` (delivery) | what a message says (`ChatPayloadValidator::DecodeValidated`, `TextSpans`) | anyone |
| `system_notice` (delivery) | key rotation, device features, relay grants, a relay's invite | a contact, our other devices |
| `group_join` (conversation) | an invite link, a request to join by it and its answers (`group_link_join`, `group_invite_link::Find`) | anyone |
| `group_event` (conversation) | a group's events (`GroupMembershipCodec`) | a group's member |
| `group_roster` (conversation) | signed changes, statements, transfers, asks and answers (`group_roster_sync_codec`) | a group's member |
| `group_picture` (conversation) | a group's picture entry (`group_picture::Decode`) | a group's member |
| `group_copy` (messaging) | a group message's copy (`GroupE2ePayloadCodec::DecodeCopyPlaintext`) | a group's member |
| `device_ask` (messaging) | asks for a card, a copy and a file, an offer, a sent copy | a contact, our other devices |
| `billing_notice` (pricing) | first-contact charges and payment promises | anyone |
| `psk_bundle` (delivery) | a pasted key, a key bundle, a fingerprint (`PskBundleCodec`, `PskFingerprint::ParseDisplay`) | whoever gave the file or text |
| `relay_answer` (delivery) | a relay's answers to the mailbox calls (`RelayMailboxClient`) | a relay |
| `peer_answer` (net_binding) | answer frames over Amp (`ReadRelayAmpAnswer`, `ChatBlobAnswers`) | a relay, a peer |
| `voice_file` (messaging) | an audio file's kind and an Ogg Opus stream (`SniffAudioContainer`, `ParseOggOpus`) | anyone |
| `file_link` (content) | a public object's tip, a relay file's link and expiry (`ParseCasPublicTip`, `RelayFileUrl`, `RelayFileGone`) | anyone, a relay |
| `contact_text` (account) | a card's text or file, a contact locator (`FindContactLocator`) | anyone |
| `saved_account` (account) | a saved account's file and a relay's copy of it (`LockerRecordFromFileJson`, `LockerSnapshotFromRecord`) | whoever gave the file, a relay |

The decoders pp-cpp-core and pp-cpp-mesh own (account cards, relay invites, a store's frames) are fuzzed there; the
targets here go through them where a message carries one.

## Checks

CI's lint job runs, and each can run locally:

| Script | Holds |
|--------|-------|
| `scripts/check/check_module_edges.py` | each module includes only itself, the modules and core capabilities below it, and the pinned libraries: nothing of live sessions, calls or devices |
| `scripts/check/tests_left_out.py --self-test` | the rule for the tests a pull request leaves out: none that what it changes can reach |
| `scripts/check/check_text_keys.py` | each module declares the catalog keys it passes to `Localized()` |
| `scripts/check/check_platform_ifdefs.sh` | OS `#ifdef`s only in the platform backends (`*_Win32.*`, `*_Darwin.*`, …) |
| `scripts/check/check_format.sh` | clang-format 23.1.5 (`pip install clang-format==23.1.5`; `--fix` formats) |
| `scripts/check/check_private_infra.sh` | no private relay deployment detail (a public repository) |
| `scripts/check/check_core_cmake_copies.sh` | the CMake modules a root loads before fetching pp-cpp-core are core's at its pin |
| `scripts/check/check_common_cmake_copies.sh` | `cmake/PpFetchPin.cmake` is pp-cpp-common's at its pin |
| `scripts/check/check_third_party_notices.py` | `THIRD_PARTY_NOTICES.md` is in step with `third_party/UPSTREAM.json`, `third_party/` and what the build fetches (pp-cpp-common's script, copied unchanged) |
| `scripts/check/check_log_text.py` | a log line writes an account, device or peer id only through `LogId` and an address only through `LogAddress` (`common/LogText.h`; pp-cpp-common's script, copied unchanged) |
