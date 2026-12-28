# Third-party notices: pp-cpp-comms

pp-cpp-comms carries no third-party code that can reach a consumer's binary or package. What it fetches from outside pp
is used only to build or test. The pp repositories it pins carry their own notices: pp-cpp-third-party's has Opus, the
audio codec of calls and voice messages.

A product that pins this repository joins this file to its own notices, as for every repository it pins (pp-specs
cpp-source-layout CS023). `third_party/UPSTREAM.json` lists the components below, and
`scripts/check/check_third_party_notices.py` keeps this file in step with it and with what the build fetches. That
script is pp-cpp-common's, copied unchanged.

## Build and test only

### GoogleTest

- **Version:** 1.14.0 (tag `v1.14.0`)
- **Source:** https://github.com/google/googletest
- **Licence:** `BSD-3-Clause`
- **In this repository:** `cmake/consumers/records/CMakeLists.txt`: the CI consumer check's own, as a project outside pp brings its own
- **Changed by pp:** no

### zlib

- **Version:** 1.3.1 (tag `v1.3.1`)
- **Source:** https://github.com/madler/zlib
- **Licence:** `Zlib`
- **In this repository:** `cmake/consumers/records/CMakeLists.txt`: the CI consumer check's own, as a project outside pp brings its own
- **Changed by pp:** no
