# pp-cpp-comms' pin list: every people-post library this repo builds against, at one release tag each, for its own CI
# (pp-dude projects/capability-repos CR012; DESIGN rule 4: an app's pin list owns the version set it ships, so an app
# building these modules passes its own tags). -D<PREFIX>_GIT_TAG=… overrides one tag for a build,
# -D<PREFIX>_SOURCE_DIR=… one library's source, -DPP_SIBLINGS_DIR=.. all of them (docs/BUILD.md).

include_guard(GLOBAL)
include(PpFetchPin)

#      repo           tag                  used by
pp_pin(pp-cpp-common  TAG v1.7.1)          # the runtime, JSON, logging
pp_pin(pp-cpp-crypto  TAG v2.0.0)          # sodium, ML-KEM / ML-DSA (namespace pp::crypto)
pp_pin(pp-cpp-amp     TAG v7.0.0)          # the Amp links (live's legs, delivery's direct transport)
pp_pin(pp-cpp-mesh    TAG v11.0.0)         # the mesh host and its services
pp_pin(pp-cpp-core    TAG v2.6.0)          # base, people, payment, net (cmake/PpCore.cmake)
pp_pin(pp-cpp-ui      TAG v0.6.4)          # SDL3 for media's devices (not built headless)
pp_pin(pp-specs       TAG v1.3.0)          # tests: the shared contracts' frozen vectors
