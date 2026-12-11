# pp-cpp-comms (people-post): the comms modules — content, delivery, pricing, conversation, account, messaging, media,
# live, calls — on pp-cpp-core, the mesh and Amp. An app builds them through cmake/PpComms.cmake; this root builds them
# on their own, with their tests, for this repo's CI (the mesh and Amp added by cmake/PpCommsMesh.cmake, since
# pp-cpp-core v3.0.0 adds neither):
#
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
#   cmake --build build -j
#   ctest --test-dir build -j
#
# -DPP_CAPABILITIES=<names> builds fewer (each with what is below it); -DPP_HEADLESS=ON leaves out media's devices and
# what needs them. Linux, macOS and Windows build and test; iOS and Android build (-DPP_BUILD_TESTS=OFF).
cmake_minimum_required(VERSION 3.24)

set(_pp_root "${CMAKE_CURRENT_SOURCE_DIR}")
list(APPEND CMAKE_MODULE_PATH "${_pp_root}/cmake")
include(CompilerCache)
pp_configure_compiler_cache()

if(CMAKE_HOST_APPLE AND NOT CMAKE_SYSTEM_NAME MATCHES "iOS|Android")
  set(PP_MACOS_DEPLOYMENT_TARGET "14.0" CACHE STRING "Minimum macOS version (CMAKE_OSX_DEPLOYMENT_TARGET)")
  if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "${PP_MACOS_DEPLOYMENT_TARGET}" CACHE STRING
      "Minimum macOS version for linked binaries" FORCE)
  endif()
endif()
if(WIN32)
  # As an app's root does: pp-cpp-crypto's BoringSSL assembles with NASM, and a library that does
  # project(... LANGUAGES C ASM) from a subdirectory (pp-cpp-ui's vendored libpng, in an app that adds it) leaves
  # CMAKE_ASM_COMPILE_OBJECT unset at generate time unless the root declares generic ASM. Generic ASM must not claim `.asm` (the extension map is last-wins: it would
  # take BoringSSL's NASM sources), and has no MSVC mapping: a cl-compatible stub, and empty runtime-library options.
  set(CMAKE_ASM_SOURCE_FILE_EXTENSIONS "s;S")
  project(pp-cpp-comms VERSION 0.16.0 LANGUAGES CXX C ASM_MASM ASM ASM_NASM)
  if(NOT CMAKE_ASM_COMPILE_OBJECT)
    set(CMAKE_ASM_COMPILE_OBJECT "<CMAKE_C_COMPILER> <DEFINES> <INCLUDES> <FLAGS> /c /Fo<OBJECT> <SOURCE>")
  endif()
  foreach(_rt MultiThreaded MultiThreadedDLL MultiThreadedDebug MultiThreadedDebugDLL)
    set(CMAKE_ASM_COMPILE_OPTIONS_MSVC_RUNTIME_LIBRARY_${_rt} "")
  endforeach()
  unset(_rt)
elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR (CMAKE_HOST_APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Android"))
  project(pp-cpp-comms VERSION 0.16.0 LANGUAGES CXX C OBJCXX) # media's devices and voice are Objective-C++ on Apple
else()
  project(pp-cpp-comms VERSION 0.16.0 LANGUAGES CXX C)
endif()

if(MSVC)
  # As an app's root does: the default (/MD) CRT for every library, no windows.h min/max macros, Windows 7+, and UTF-8
  # sources (without /utf-8, MSVC on a non-English Windows reads them in the local code page: C4819).
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL" CACHE STRING "MSVC runtime library" FORCE)
  add_compile_definitions(NOMINMAX _WIN32_WINNT=0x0601)
  add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>")
endif()

set(PP_HEADLESS OFF CACHE BOOL "Leave out media's devices and what needs them (calls, voice messages)")
set(PP_VERSION "0.0.0" CACHE STRING "The app's version (an app passes its own)")
option(PP_COMMS_TESTS "Build the modules' own tests (an app building the modules leaves them off)" ON)
set(PP_CAPABILITIES_DEFAULT "messaging;calls") # all nine
set(PP_APP_ROOT "${_pp_root}")

include(PpPins)
include(PpCore) # pp-cpp-core at its pin: its cmake/ joins the module path
include(PpComms)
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

# The lab's node (tools/lab/README.md): comms' call stack with no GUI, run in the lab's network namespaces. Its
# in-memory stores are the modules' testing kits, built with PP_BUILD_TESTS.
option(PP_COMMS_BUILD_LAB "Build the lab node (pp-comms-lab-node)" OFF)
if(PP_COMMS_BUILD_LAB)
  if(NOT PP_BUILD_TESTS)
    message(FATAL_ERROR "PP_COMMS_BUILD_LAB needs PP_BUILD_TESTS (the lab node's in-memory stores)")
  endif()
  add_subdirectory(tools/lab)
endif()
