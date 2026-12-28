# Releasing pp-cpp-comms

<!-- Moved here from the app's repo with the comms modules, 2026-12-06; earlier history is there. -->

A library: it releases tags, nothing else. Every PR lands on `main` ([build CI](../.github/workflows/build.yml)).
A release rides the feature PR that makes it: its last commit, `release: vX.Y.Z`, moves
`project(pp-cpp-comms VERSION …)` in `CMakeLists.txt` (no separate release PR). Once every check of that PR has
passed and it is merged, the merge commit is the release's tag:

```sh
git tag -a vX.Y.Z <merge commit> -m "pp-cpp-comms X.Y.Z"
git push origin vX.Y.Z
```

Semver on the modules' public surface: their `types/`, `testing/`, and what each `interface.txt` names. A change
there that breaks an app is a major version. `testing/` and the `[testing]` sections are held to it for a consumer's tests
alone: product code that includes them has no promise. The first is `v0.1.0`, the state the app's `modules/` had when they left
it; 0.x while the realtime plane's live-session work settles here.

**Pins:** an app pins a tag (in its own pin list), and moves it in a pins-only PR after the tag. To work on
both at once, build the app against a checkout: `-DPP_CPP_COMMS_SOURCE_DIR=…`, or `-DPP_SIBLINGS_DIR=..` for every
library. pp-cpp-comms moves its own pins (pp-cpp-core and the libraries below) first, then tags; the app follows.
