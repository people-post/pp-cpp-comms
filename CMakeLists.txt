# pp-cpp-comms (people-post): the comms modules — content, delivery, pricing, conversation, account, messaging, media,
# live, calls — on pp-cpp-core, the mesh and Amp. Another project adds this root (add_subdirectory, FetchContent,
# pp_pin_make_available; docs/BUILD.md) and gets the modules it asks for (PP_CAPABILITIES); an app may instead include
# cmake/PpComms.cmake, which builds the same targets. As the top-level project the root also builds the tests, for this
# repo's CI (the mesh and Amp added by cmake/PpCommsMesh.cmake, since pp-cpp-core v3.0.0 adds neither):
#
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
#   cmake --build build -j
#   ctest --test-dir build -j
#
# -DPP_CAPABILITIES=<names> builds fewer (each with what is below it); -DPP_HEADLESS=ON leaves out media's devices and
# what needs them. Linux, macOS and Windows build and test; iOS and Android build (-DPP_COMMS_BUILD_TESTS=OFF).
cmake_minimum_required(VERSION 3.24)

set(_pp_root "${CMAKE_CURRENT_SOURCE_DIR}")
list(APPEND CMAKE_MODULE_PATH "${_pp_root}/cmake")
# PROJECT_IS_TOP_LEVEL is not known before project(): the same question, asked of the source tree.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(_pp_top TRUE)
else()
  set(_pp_top FALSE)
endif()
# What only this repo's own CI uses stays out of another project's build (pp-specs cpp-source-layout CS013): the
# compiler cache and the macOS deployment target are the consumer's. CompilerCache still loads: pp-cpp-core's root
# module calls its finalize step, which does nothing without the cache.
include("${_pp_root}/cmake/CompilerCache.cmake")
if(_pp_top)
  pp_configure_compiler_cache()
  if(CMAKE_HOST_APPLE AND NOT CMAKE_SYSTEM_NAME MATCHES "iOS|Android" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS version for linked binaries")
  endif()
endif()
if(WIN32)
  # As an app's root does: pp-cpp-crypto's BoringSSL assembles with NASM, and a library that does
  # project(... LANGUAGES C ASM) from a subdirectory (pp-cpp-ui's vendored libpng, in an app that adds it) leaves
  # CMAKE_ASM_COMPILE_OBJECT unset at generate time unless the root declares generic ASM. Generic ASM must not claim `.asm` (the extension map is last-wins: it would
  # take BoringSSL's NASM sources), and has no MSVC mapping: a cl-compatible stub, and empty runtime-library options.
  set(CMAKE_ASM_SOURCE_FILE_EXTENSIONS "s;S")
  project(pp-cpp-comms VERSION 0.17.1 LANGUAGES CXX C ASM_MASM ASM ASM_NASM)
  if(NOT CMAKE_ASM_COMPILE_OBJECT)
    set(CMAKE_ASM_COMPILE_OBJECT "<CMAKE_C_COMPILER> <DEFINES> <INCLUDES> <FLAGS> /c /Fo<OBJECT> <SOURCE>")
  endif()
  foreach(_rt MultiThreaded MultiThreadedDLL MultiThreadedDebug MultiThreadedDebugDLL)
    set(CMAKE_ASM_COMPILE_OPTIONS_MSVC_RUNTIME_LIBRARY_${_rt} "")
  endforeach()
  unset(_rt)
elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR (CMAKE_HOST_APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Android"))
  project(pp-cpp-comms VERSION 0.17.1 LANGUAGES CXX C OBJCXX) # media's devices and voice are Objective-C++ on Apple
else()
  project(pp-cpp-comms VERSION 0.17.1 LANGUAGES CXX C)
endif()

# Release unless the command line says otherwise, for this repo's own builds (a single-config generator, no build type
# given). Inside another project the build type is the consumer's (CS018).
if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
if(MSVC AND PROJECT_IS_TOP_LEVEL)
  # As an app's root does, for this repo's own CI: the default (/MD) CRT for every library, no windows.h min/max
  # macros, Windows 7+, for everything in the build. Inside another project these are the consumer's to choose
  # (docs/BUILD.md; CS018); this repo's own targets carry what they need (cmake/PpCommsModule.cmake).
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "MSVC runtime library")
  add_compile_definitions(NOMINMAX _WIN32_WINNT=0x0601)
  add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>")
endif()

# Tests are this repo's own CI's: on as the top-level project, off inside another project's build (CS014). The old
# switches (-DPP_BUILD_TESTS=OFF, -DPP_COMMS_TESTS=OFF) still turn them off at the top level, for this release (CS018).
set(_pp_tests_default ${PROJECT_IS_TOP_LEVEL})
if(PROJECT_IS_TOP_LEVEL)
  foreach(_pp_old PP_BUILD_TESTS PP_COMMS_TESTS)
    if(DEFINED ${_pp_old} AND NOT ${_pp_old})
      message(DEPRECATION "${_pp_old} is now PP_COMMS_BUILD_TESTS (pp-specs cpp-source-layout CS018)")
      set(_pp_tests_default OFF)
    endif()
  endforeach()
endif()
option(PP_COMMS_BUILD_TESTS "Build pp-cpp-comms' tests" ${_pp_tests_default})
# The lab's node (tools/lab/README.md): comms' call stack with no GUI, run in the lab's network namespaces, over the
# modules' in-memory testing kits. It needs more than the default build (a GUI build, the kits), so it stays off until
# the lab's own job turns it on (CS014).
option(PP_COMMS_BUILD_LAB "Build the lab node (pp-comms-lab-node)" OFF)

set(PP_HEADLESS OFF CACHE BOOL "Leave out media's devices and what needs them (calls, voice messages)")
# pp-cpp-core's root module, included below, reads these as plain variables: the build's tests and the testing/ kits
# (the lab's stores) follow this repo's switches, not a consumer's PP_BUILD_TESTS, and the version its product target
# names is the consumer's when it set one. Plain variables stay in this directory (CS018).
if(PP_COMMS_BUILD_TESTS OR PP_COMMS_BUILD_LAB)
  set(PP_BUILD_TESTS ON)
else()
  set(PP_BUILD_TESTS OFF)
endif()
if(NOT DEFINED PP_VERSION)
  set(PP_VERSION "${PROJECT_VERSION}")
endif()
set(PP_CAPABILITIES_DEFAULT "messaging;calls") # all nine
set(PP_APP_ROOT "${_pp_root}")

# By path: a consumer's own PpPins on the module path is not this one.
include("${_pp_root}/cmake/PpPins.cmake")
# googletest is pp-cpp-third-party's (CS020), added before pp-cpp-core's root module, which then keeps it; a build that
# already has one keeps its own (CS015).
if(PP_BUILD_TESTS AND NOT TARGET GTest::gtest)
  pp_pin_make_available(pp-cpp-third-party)
endif()
include("${_pp_root}/cmake/PpCore.cmake") # pp-cpp-core at its pin: its cmake/ joins the module path
include("${_pp_root}/cmake/PpComms.cmake")
set(PP_CAPABILITY_ORDER_EXTRA ${PP_COMMS_MODULES})
set(PP_CAPABILITIES_APP_MODULES PpCommsMesh) # pp-cpp-amp and pp-cpp-mesh, which core v3 no longer adds
include(PpCapabilitiesRoot) # pp-cpp-core's: the build's settings, the dependencies, core's folders

set(_pp_modules "")
foreach(_pp_m IN LISTS PP_COMMS_MODULES)
  if(_pp_m IN_LIST PP_CAPABILITIES_BUILT)
    list(APPEND _pp_modules ${_pp_m})
  endif()
endforeach()
pp_comms_add_modules(${_pp_modules})
foreach(_pp_m IN LISTS _pp_modules)
  pp_capabilities_check_links("${_pp_root}/modules/${_pp_m}") # a module links nothing above it
endforeach()

if(PP_COMMS_BUILD_LAB)
  add_subdirectory(tools/lab)
endif()
