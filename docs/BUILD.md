# Building pp-cpp-comms

<!-- Moved here from the app's repo with the comms modules, 2026-12-06; earlier history is there. -->

As the top-level project, the root builds the twelve modules, pp-cpp-core's capabilities below them, and the modules'
tests (core's own tests run in core's CI):

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -j
```

| Option | Default | |
|--------|---------|---|
| `PP_CAPABILITIES` | `net_binding;calls_binding;voice_binding` (all twelve) | the modules to build, each with what is below it (`-DPP_CAPABILITIES=live`) |
| `PP_HEADLESS` | `OFF` | `ON` takes pp-cpp-media's types alone (no devices, no SDL3, no Opus) and leaves out what needs its engine: calls, voice messages |
| `PP_COMMS_BUILD_TESTS` | `ON` as the top-level project, `OFF` inside another | the tests and the `testing/` kits (`OFF` on iOS and Android); `PP_BUILD_TESTS` and `PP_COMMS_TESTS`, the old names, are no longer read |
| `PP_COMMS_BUILD_LAB` | `OFF` | the lab's node, `pp-comms-lab-node` (with the `testing/` kits it needs; `tools/lab/README.md`) |
| `PP_COMMS_WARNINGS_AS_ERRORS` | the build's `PP_WARNINGS_AS_ERRORS` when set, else on only as the top-level project | `-Werror` / `/WX` on this repo's targets |
| `PP_COMPILER_CACHE` | `OFF` | ccache / sccache when found (top level only) |

`ctest -L '^capability:<name>$'` runs one module's tests; `cmake --build build --target pp_capability_<name>_tests`
builds them.

Linux needs PulseAudio and ALSA development packages for real audio (`libpulse-dev libasound2-dev`), and libva for
hardware H.264 (`libva-dev`; without it the codec falls back to a stub). Windows builds need nasm (pp-cpp-crypto's
BoringSSL). iOS and Android build the libraries (`-DCMAKE_SYSTEM_NAME=iOS`, or the NDK's toolchain file) with
`-DPP_COMMS_BUILD_TESTS=OFF`: see `.github/workflows/build.yml`.

## Live alone

A product that uses only the live-session engine (live-products LP001) builds `live` and what is below it, without
media's devices or calls:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DPP_CAPABILITIES=live -DPP_HEADLESS=ON
cmake --build build --target pp_live_hub
```

It links `pp_live_hub` and includes through `modules/` (`"live/hub/LiveSession.h"`, `"live/hub/LiveHost.h"`). What it
may include is listed in `modules/live/interface.txt`: the session, its participants, events, ports, signals and data
track (`[app]`), and the host it builds once per device (`[composition]`). A product whose sessions carry data only
lends its `LiveHost` no media engine: its sessions take `LiveNoMediaEngine`, which captures and plays nothing.

A product that adds this repo to its own build sets `PP_CAPABILITIES=live` and `PP_HEADLESS=ON` before adding it (next
section), and links `pp_live_hub`; [`cmake/consumers/live`](../cmake/consumers/live/CMakeLists.txt) is such a product.

## Inside another project

Add the repository's root, at a release tag (pp-specs
[cpp-source-layout § 8](https://github.com/people-post/pp-specs/blob/main/programs/cpp-source-layout/README.md)):

```cmake
set(PP_CAPABILITIES live)   # the modules it needs, each with what is below it (default: all)
set(PP_HEADLESS ON)         # media's types alone (no devices, no SDL3), no calls
include(FetchContent)
FetchContent_Declare(pp_cpp_comms
  GIT_REPOSITORY https://github.com/people-post/pp-cpp-comms.git
  GIT_TAG v0.17.0)
FetchContent_MakeAvailable(pp_cpp_comms)   # or add_subdirectory(<checkout>), or pp_pin + pp_pin_make_available
target_link_libraries(your_target PRIVATE pp_live_hub)
```

An app that already builds pp-cpp-core's capabilities may instead include `cmake/PpComms.cmake` and call
`pp_comms_add_modules(<names>)`, which builds the same targets.

What it needs and what it reads:

- **CMake** 3.24 or newer.
- **Languages:** C and C++ (`project()` must enable both); on Windows also the assembler languages pp-cpp-crypto's
  BoringSSL needs (`ASM_NASM`; see pp-cpp-crypto's docs/BUILD.md); on Apple, Objective-C++ (`OBJCXX`) for media's
  devices and voice messages unless headless. **C++20**.
- **The libraries below it:** pp-cpp-common, pp-cpp-crypto, pp-cpp-mesh-types, pp-cpp-amp, pp-cpp-mesh, pp-cpp-core,
  pp-cpp-media, and unless headless what media's devices need (pp-cpp-sdl) and pp-cpp-third-party (its Opus, from
  v1.3.0). A build that pinned one first (`pp_pin`) keeps its tag; `pp_pins_from(pp-cpp-comms)` takes this repository's
  whole set, the one its CI tested (CS017);
  otherwise its pins ([`cmake/PpPins.cmake`](../cmake/PpPins.cmake)) are fetched.
- **Shared libraries:** a googletest (`GTest::gtest`), zlib (`ZLIB::ZLIB`) or Opus (`Opus::opus`) the build already has
  is used as it is, so define them where this repository can see them (at the root, or `IMPORTED GLOBAL`). Opus and
  SDL3 come in only for a GUI build (media's engine and devices, voice messages); a headless one, such as live alone,
  adds neither. SDL3 must be pp-cpp-sdl's (its patches); any other SDL3 stops the configure.
- **Windows:** its targets carry `NOMINMAX` and build with `/utf-8`. It does not choose the MSVC runtime library or
  `_WIN32_WINNT`: the consumer's settings apply (pp's own builds use `/MD` and `0x0601`).
- **Options:** `PP_CAPABILITIES`, `PP_HEADLESS`, `PP_COMMS_BUILD_TESTS` and `PP_COMMS_BUILD_LAB` (off inside another
  project), `PP_COMMS_WARNINGS_AS_ERRORS`, and the pins' variables (`PP_CPP_<NAME>_GIT_TAG`,
  `PP_CPP_<NAME>_SOURCE_DIR`, `PP_SIBLINGS_DIR`).
- Its CMake, and pp-cpp-core's root module it builds the capabilities with, set no cache value of anyone else's,
  force none, and add no directory-wide definitions.

CI's `consumer` job builds and runs [`cmake/consumers/live`](../cmake/consumers/live/CMakeLists.txt), a product that
uses only live and defines its own googletest and zlib first, and configures it again with this repository's tests on.

## Pins and sibling builds

The libraries it builds on are pinned in [`cmake/PpPins.cmake`](../cmake/PpPins.cmake), one tag each.
`-D<PREFIX>_GIT_TAG=…` overrides one tag, `-D<PREFIX>_SOURCE_DIR=…` builds one library from a checkout, and
`-DPP_SIBLINGS_DIR=..` builds every one from checkouts beside this one. In one configure the first pin of a library
wins, so an app's own pins keep their tags. [`cmake/PpFetchPin.cmake`](../cmake/PpFetchPin.cmake) is a byte-for-byte
copy of pp-cpp-common's, the canonical one, at the pinned tag (`scripts/check/check_common_cmake_copies.sh`);
`cmake/CompilerCache.cmake` and `HostCores.cmake` are copies of pp-cpp-core's at its pin (the root loads them before
fetching it; `scripts/check/check_core_cmake_copies.sh`). A change to a copy goes to its owner first. pp-cpp-core adds
neither pp-cpp-amp nor pp-cpp-mesh since v3.0.0: `cmake/PpCommsMesh.cmake` adds them for the modules on the mesh
(delivery, live, messaging, calls), through `cmake/PpCppAmp.cmake` and `cmake/PpCppMesh.cmake`. They are this repo's
own; when another build adds this one, that build's own modules come first on its module path and are the ones loaded.

**pp-cpp-media** is added by `cmake/PpCppMedia.cmake` when a module that uses it is built (live, calls, voice_binding;
`PP_COMMS_ON_MEDIA`), unless the build has it already. Headless, it is its types alone; with this build's tests, its test
kit comes too (`PP_MEDIA_TESTING`). Its own pins bring pp-cpp-sdl: a build that added pp-cpp-sdl already keeps it, and
any other SDL3 stops the configure (pp-cpp-media's docs/BUILD.md). A build cannot hold two copies of media: before
v0.94.0 this repository built its own, so a build moves to v0.94.0 and to pp-cpp-media together.

## CI

`.github/workflows/build.yml`'s `changes` job plans the run:

| Change | Plan | Builds | Last check |
|--------|------|--------|------------|
| Docs only (`*.md`, `docs/`, `projects/`, `LICENSE`) | none | nothing (lint runs) | `draft` on a draft PR, else `required` |
| A draft PR | draft | Linux (Release, with the lab's node), the full run's Linux job unchanged | `draft` |
| A PR marked ready, a draft labelled `ci-full`, a push to main, a tag, a manual run | full | Linux (and headless), macOS, Windows, iOS, Android, the sanitizers, the fuzz targets, the consumer | `required` |

A draft's run is the quick check while the work goes on; marking it ready runs again, and that full run is the one
branch protection reads (`required`, which a draft plan never reports). `ci-full` takes effect from the draft's next
push (a manual run, `gh workflow run build.yml --ref <branch>`, is the one-off form). The last job checks the run
against its plan: each planned job passed, each unplanned one was skipped; a planned job skipped fails it. The
`sanitizers` job runs the same ctest on Linux under ASan, UBSan and LSan ([Sanitizer builds](#sanitizer-builds)).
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
ASAN_OPTIONS=detect_leaks=1 LSAN_OPTIONS=suppressions=$PWD/cmake/lsan-suppressions.txt \
  ctest --test-dir build-san -j --timeout 900 -LE membership-full
```

`cmake/sanitizer-ignorelist.txt` (Clang) and `cmake/lsan-suppressions.txt` list code outside this repo whose reports
are its owner's, each with the pin that drops it. A report in this repo's own code is fixed, not listed.

## Fuzz targets

A decoder of bytes someone else wrote has a fuzz target beside its tests (pp-specs cpp-source-layout CS027), made by
`pp_comms_add_fuzz_target()` (`cmake/PpCommsModule.cmake`): the target `pp_comms_fuzz_<kind>`, its source
`tests/fuzz/<kind>_fuzz.cpp`, its seeds `tests/fuzz/<kind>/`. In CI's `fuzz` job each runs its seeds and then a fixed
number of inputs from a fixed seed; in every other build it replays its seeds as a test. An input that found a fault
stays as a seed, named for what it found.

```sh
cmake -S . -B build-fuzz -G Ninja -DCMAKE_BUILD_TYPE=Release -DPP_HEADLESS=ON -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_FLAGS=-fsanitize=fuzzer-no-link -DCMAKE_CXX_FLAGS=-fsanitize=fuzzer-no-link \
  -DPP_FUZZ=ON -DPP_SANITIZE=address,undefined
cmake --build build-fuzz --target pp_fuzz_targets
ctest --test-dir build-fuzz -L fuzz --output-on-failure
```

`PP_FUZZ_SEARCH_SECONDS=<n>` for that `ctest` searches n seconds from a new seed instead.

| Target | Decodes | Who can send it |
|--------|---------|-----------------|
| `pp_comms_fuzz_live_path_messages` | the live paths' control messages (`DecodeLivePathMessage`) | the other end of a live session |

## Checks

CI's lint job runs, and each can run locally:

| Script | Holds |
|--------|-------|
| `scripts/check/check_module_edges.py` | each module includes only itself, the modules and core capabilities below it, and the pinned libraries; the records include nothing of the realtime half or of pp-cpp-media |
| `scripts/check/check_media_interface.py <source>` | what is included of pp-cpp-media is its public surface: `types/`, its `interface.txt`, and from tests what it has for tests (`<source>`: its tree at the pin; the floors check fetches one) |
| `scripts/check/tests_left_out.py --self-test` | the rule for the tests a pull request leaves out: none that what it changes can reach |
| `scripts/check/check_text_keys.py` | each module declares the catalog keys it passes to `Localized()` |
| `scripts/check/check_platform_ifdefs.sh` | OS `#ifdef`s only in the platform backends (`*_Win32.*`, `*_Darwin.*`, …) |
| `scripts/check/check_owner_runners.sh` | only a hub's runner posts, schedules or waits |
| `scripts/check/check_format.sh` | clang-format 23.1.5 (`pip install clang-format==23.1.5`; `--fix` formats) |
| `scripts/check/check_private_infra.sh` | no private relay deployment detail (a public repository) |
| `scripts/check/check_core_cmake_copies.sh` | the CMake modules a root loads before fetching pp-cpp-core are core's at its pin |
| `scripts/check/check_common_cmake_copies.sh` | `cmake/PpFetchPin.cmake` is pp-cpp-common's at its pin |
| `scripts/check/check_third_party_notices.py` | `THIRD_PARTY_NOTICES.md` is in step with `third_party/UPSTREAM.json`, `third_party/` and what the build fetches (pp-cpp-common's script, copied unchanged) |
| `scripts/check/check_log_text.py` | a log line writes an account, device or peer id only through `LogId` and an address only through `LogAddress` (`common/LogText.h`; pp-cpp-common's script, copied unchanged) |
