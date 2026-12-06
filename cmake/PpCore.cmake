# pp-cpp-core (pp-dude projects/capability-repos CR027): base, people, payment and net, with the cmake helpers they
# build with (Platform, the capability and test helpers, the library pins' Pp<Lib>.cmake) and their vendored curl,
# zlib and googletest. Fetched at its pin (cmake/PpPins.cmake), or from a checkout (-DPP_CPP_CORE_SOURCE_DIR=…,
# -DPP_SIBLINGS_DIR=..), and never added as a project: cmake/PpCapabilitiesRoot.cmake (core's) adds its folders.
include_guard(GLOBAL)

pp_pin_make_available(pp-cpp-core FILES_ONLY)
pp_pin_source_dir(pp-cpp-core PP_CPP_CORE_DIR)
list(APPEND CMAKE_MODULE_PATH "${PP_CPP_CORE_DIR}/cmake")
