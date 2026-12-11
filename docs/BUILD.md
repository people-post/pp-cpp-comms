# Building pp-cpp-comms

<!-- Moved here from the app's repo with the comms modules, 2026-12-06; earlier history is there. -->

The root builds the nine modules, pp-cpp-core's capabilities below them, and their tests:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -j
```

| Option | Default | |
|--------|---------|---|
| `PP_CAPABILITIES` | `messaging;calls` (all nine) | the modules to build, each with what is below it (`-DPP_CAPABILITIES=live`) |
| `PP_HEADLESS` | `OFF` | `ON` leaves out media's devices (SDL3, from pp-cpp-sdl) and what needs them: calls, voice messages |
| `PP_BUILD_TESTS` | `ON` | the tests and the `testing/` kits (`OFF` on iOS and Android) |
| `PP_COMMS_TESTS` | `ON` here, `OFF` in an app | the modules' own test executables |
| `PP_COMPILER_CACHE` | `OFF` | ccache / sccache when found |

`ctest -L '^capability:<name>$'` runs one module's tests; `cmake --build build --target pp_capability_<name>_tests`
builds them.

Linux needs PulseAudio and ALSA development packages for real audio (`libpulse-dev libasound2-dev`), and libva for
hardware H.264 (`libva-dev`; without it the codec falls back to a stub). Windows builds need nasm (pp-cpp-crypto's
BoringSSL). iOS and Android build the libraries (`-DCMAKE_SYSTEM_NAME=iOS`, or the NDK's toolchain file) with
`-DPP_BUILD_TESTS=OFF`: see `.github/workflows/build.yml`.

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

A product that adds this repo to its own build (`add_subdirectory`, or FetchContent) sets `PP_CAPABILITIES=live` and
`PP_HEADLESS=ON` before adding it, and links `pp_live_hub`. Three things its build needs:

- its `project()` enables C as well as C++ (the libraries below include C sources);
- `PP_BUILD_TESTS=OFF` when it brings its own googletest (both would add it at the same place in the build tree);
- this repo added before pp-cpp-ui when it uses that too: pp-cpp-core adds its vendored zlib (target `zlib`) whatever
  is defined already, and pp-cpp-ui adds its own only when no `zlib` target exists.

## Pins and sibling builds

The libraries it builds on are pinned in [`cmake/PpPins.cmake`](../cmake/PpPins.cmake), one tag each.
`-D<PREFIX>_GIT_TAG=…` overrides one tag, `-D<PREFIX>_SOURCE_DIR=…` builds one library from a checkout, and
`-DPP_SIBLINGS_DIR=..` builds every one from checkouts beside this one. `cmake/CompilerCache.cmake`,
`HostCores.cmake` and `PpFetchPin.cmake` are copies of pp-cpp-core's at its pin (the root loads them before fetching
it); `scripts/check/check_core_cmake_copies.sh` keeps them so. pp-cpp-core adds neither pp-cpp-amp nor pp-cpp-mesh since
v3.0.0: `cmake/PpCommsMesh.cmake` adds them for the modules on the mesh (delivery, live, messaging, calls), through
`cmake/PpCppAmp.cmake` and `cmake/PpCppMesh.cmake`. They are this repo's own; when another build adds this one, that
build's own modules come first on its module path and are the ones loaded.

Media's devices take SDL3 from **pp-cpp-sdl** (pp-specs cpp-source-layout CS022), pinned here and added by
`cmake/PpCommsSdl.cmake` for a GUI build. A build that added pp-cpp-sdl already (an app, or pp-cpp-ui before this repo)
keeps it, with the SDL options it set; any other SDL3 stops the configure, since it lacks pp's patches. This repo sets
no SDL option: media needs camera and audio, which are on by pp-cpp-sdl's defaults, so a build that turns either off
before adding it leaves media without that device.

## CI

`.github/workflows/build.yml`'s `changes` job decides what a change needs built, as pp-cpp-core's does:

| Change | Builds |
|--------|--------|
| Docs only (`*.md`, `docs/`, `LICENSE`) | nothing (lint runs) |
| A draft PR, or a PR that touches nothing a platform builds differently (outside `modules/`, `cmake/`, `CMakeLists.txt`, `third_party/`, `.gitattributes`, the workflow) | Linux and Linux headless |
| Any other PR, a push to main, a tag, a manual run | every platform: Linux (and headless), macOS, Windows, iOS, Android |

`required` passes when every job passed or was skipped as planned, and fails when a planned build was skipped. Pushes
to main save the compiler caches every later run restores.

## Checks

CI's lint job runs, and each can run locally:

| Script | Holds |
|--------|-------|
| `scripts/check/check_module_edges.py` | each module includes only itself, the modules and core capabilities below it, and the pinned libraries |
| `scripts/check/check_text_keys.py` | each module declares the catalog keys it passes to `Localized()` |
| `scripts/check/check_platform_ifdefs.sh` | OS `#ifdef`s only in the platform backends (`*_Win32.*`, `*_Darwin.*`, …) |
| `scripts/check/check_owner_runners.sh` | only a hub's runner posts, schedules or waits |
| `scripts/check/check_format.sh` | clang-format 23.1.5 (`pip install clang-format==23.1.5`; `--fix` formats) |
| `scripts/check/check_private_infra.sh` | no private relay deployment detail (a public repository) |
| `scripts/check/check_core_cmake_copies.sh` | the CMake modules a root loads before fetching pp-cpp-core are core's at its pin |
