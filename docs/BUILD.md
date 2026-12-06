# Building pp-cpp-comms

<!-- Moved from pp-dude's docs/BUILD.md with the comms modules (capability-repos CR030), 2026-12-06; earlier history is pp-dude's. -->

The root builds the nine modules, pp-cpp-core's capabilities below them, and their tests:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build -j
```

| Option | Default | |
|--------|---------|---|
| `PP_CAPABILITIES` | `messaging;calls` (all nine) | the modules to build, each with what is below it (`-DPP_CAPABILITIES=live`) |
| `PP_HEADLESS` | `OFF` | `ON` leaves out media's devices (SDL3) and what needs them: calls, voice messages |
| `PP_BUILD_TESTS` | `ON` | the tests and the `testing/` kits (`OFF` on iOS and Android) |
| `PP_COMMS_TESTS` | `ON` here, `OFF` in an app | the modules' own test executables |
| `PP_COMPILER_CACHE` | `OFF` | ccache / sccache when found |

`ctest -L '^capability:<name>$'` runs one module's tests; `cmake --build build --target pp_capability_<name>_tests`
builds them.

Linux needs PulseAudio and ALSA development packages for real audio (`libpulse-dev libasound2-dev`), and libva for
hardware H.264 (`libva-dev`; without it the codec falls back to a stub). Windows builds need nasm (pp-cpp-crypto's
BoringSSL). iOS and Android build the libraries (`-DCMAKE_SYSTEM_NAME=iOS`, or the NDK's toolchain file) with
`-DPP_BUILD_TESTS=OFF`: see `.github/workflows/build.yml`.

## Pins and sibling builds

The libraries it builds on are pinned in [`cmake/PpPins.cmake`](../cmake/PpPins.cmake), one tag each.
`-D<PREFIX>_GIT_TAG=…` overrides one tag, `-D<PREFIX>_SOURCE_DIR=…` builds one library from a checkout, and
`-DPP_SIBLINGS_DIR=..` builds every one from checkouts beside this one. `cmake/CompilerCache.cmake`,
`HostCores.cmake` and `PpFetchPin.cmake` are copies of pp-cpp-core's at its pin (the root loads them before fetching
it); `scripts/check/check_core_cmake_copies.sh` keeps them so.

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
