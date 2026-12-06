# Releasing pp-cpp-comms

<!-- Moved from pp-dude's docs/RELEASE.md with the comms modules (capability-repos CR030), 2026-12-06; earlier history is pp-dude's. -->

A library: it releases tags, nothing else. Every PR lands on `main` ([build CI](../.github/workflows/build.yml));
once main's build has passed, a release is a tag on it:

```sh
git tag -a vX.Y.Z <commit> -m "pp-cpp-comms X.Y.Z"
git push origin vX.Y.Z
```

Semver on the modules' public surface: their `types/`, `testing/`, and what each `interface.txt` names. A change
there that breaks an app is a major version. The first is `v0.1.0`, the state pp-dude's `modules/` had when they left
it; 0.x while the realtime plane's live-session work settles here.

**Pins:** an app pins a tag (pp-dude: `cmake/PpPins.cmake`), and moves it in a pins-only PR after the tag. To work on
both at once, build the app against a checkout: `-DPP_CPP_COMMS_SOURCE_DIR=…`, or `-DPP_SIBLINGS_DIR=..` for every
library. pp-cpp-comms moves its own pins (pp-cpp-core and the libraries below) first, then tags; the app follows.
