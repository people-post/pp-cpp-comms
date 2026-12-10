# pp-cpp-comms' pin list: every people-post library this repo builds against, at one release tag each, for its own CI
# (pp-dude projects/capability-repos CR012; DESIGN rule 4: an app's pin list owns the version set it ships, so an app
# building these modules passes its own tags). -D<PREFIX>_GIT_TAG=… overrides one tag for a build,
# -D<PREFIX>_SOURCE_DIR=… one library's source, -DPP_SIBLINGS_DIR=.. all of them (docs/BUILD.md).

include_guard(GLOBAL)
include(PpFetchPin)

#      repo              tag                  used by
pp_pin(pp-cpp-common     TAG v1.8.0)          # the runtime, JSON, logging
pp_pin(pp-cpp-crypto     TAG v2.0.0)          # sodium, ML-KEM / ML-DSA (namespace pp::crypto)
pp_pin(pp-cpp-mesh-types TAG v2.0.0)          # the mesh's vocabulary (pp-cpp-core's cmake/PpCppMeshTypes.cmake)
pp_pin(pp-cpp-amp        TAG v8.0.1)          # the Amp links (cmake/PpCppAmp.cmake): delivery's direct transport
pp_pin(pp-cpp-mesh       TAG v12.0.0)         # the mesh host, its services and a call's live paths (cmake/PpCppMesh.cmake)
pp_pin(pp-cpp-core       TAG v4.0.0)          # base, people, payment, net (cmake/PpCore.cmake)
pp_pin(pp-cpp-ui         TAG v0.6.4)          # SDL3 for media's devices (not built headless)
pp_pin(pp-specs          TAG v1.3.0)          # tests: the shared contracts' frozen vectors
