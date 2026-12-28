# pp-cpp-comms' pin list: every people-post library this repo builds against, at one release tag each: the set its CI
# tests together. In another project's build the first pin of a library wins (pp-specs cpp-source-layout CS016), so a
# consumer's own pins, read first, keep their tags, and pp_pins_from(pp-cpp-comms) takes this set (CS017).
# -D<PREFIX>_GIT_TAG=… overrides one tag for a build, -D<PREFIX>_SOURCE_DIR=… one library's source, -DPP_SIBLINGS_DIR=..
# all of them (docs/BUILD.md).

include_guard(GLOBAL)
include(PpFetchPin)

#      repo                tag                 used by
pp_pin(pp-cpp-common      TAG v1.17.0)        # the runtime, JSON, logging
pp_pin(pp-cpp-crypto      TAG v2.5.0)         # sodium, ML-KEM / ML-DSA (namespace pp::crypto)
pp_pin(pp-cpp-mesh-types  TAG v3.0.0)         # the mesh's vocabulary (pp-cpp-core's cmake/PpCppMeshTypes.cmake)
pp_pin(pp-cpp-amp         TAG v9.17.0)        # the Amp links (cmake/PpCppAmp.cmake): delivery's direct transport
pp_pin(pp-cpp-mesh        TAG v16.3.1)        # the mesh host, its services (cmake/PpCppMesh.cmake)
pp_pin(pp-cpp-core        TAG v9.1.0)         # base, people, payment, net (cmake/PpCore.cmake)
pp_pin(pp-cpp-media       TAG v1.0.1)         # media's devices, codecs, engine; headless: types (cmake/PpCppMedia.cmake)
pp_pin(pp-cpp-third-party TAG v1.3.0)         # Opus (not built headless; cmake/PpCommsDependencies.cmake); tests: googletest
pp_pin(pp-specs           TAG v1.17.0)        # tests: the shared contracts' frozen vectors
