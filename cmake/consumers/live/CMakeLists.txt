# A minimal project that uses only the live-session engine (live-products LP001) and adds pp-cpp-comms the documented
# way (docs/BUILD.md), after its own googletest and zlib, as a project outside pp would (pp-specs cpp-source-layout
# CS019). CI configures and builds it; with -DPP_COMMS_BUILD_TESTS=ON it also checks that pp-cpp-comms' tests take this
# googletest instead of adding a second one.
#
#   cmake -S cmake/consumers/live -B build-consumer [-DPP_CPP_COMMS_DIR=<checkout>]

cmake_minimum_required(VERSION 3.24)
project(pp_comms_live_consumer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The consumer's own googletest and zlib, made available before pp-cpp-comms.
include(FetchContent)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_Declare(googletest GIT_REPOSITORY https://github.com/google/googletest.git GIT_TAG v1.14.0)
set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_Declare(zlib GIT_REPOSITORY https://github.com/madler/zlib.git GIT_TAG v1.3.1)
FetchContent_MakeAvailable(googletest zlib)
target_include_directories(zlibstatic INTERFACE "${zlib_SOURCE_DIR}" "${zlib_BINARY_DIR}")
add_library(ZLIB::ZLIB ALIAS zlibstatic)

# Live alone: the live module and what is below it, no media devices, no calls.
set(PP_CAPABILITIES live CACHE STRING "")
set(PP_HEADLESS ON CACHE BOOL "")
get_filename_component(_default_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(PP_CPP_COMMS_DIR "${_default_dir}" CACHE PATH "The pp-cpp-comms checkout to add")
add_subdirectory("${PP_CPP_COMMS_DIR}" pp-cpp-comms)

if((TARGET pp_capability_live_tests OR TARGET pp_live_testing) AND NOT PP_COMMS_BUILD_TESTS)
  message(FATAL_ERROR "pp-cpp-comms added its tests or testing kits inside another project's build")
endif()
if(TARGET pp-comms-lab-node)
  message(FATAL_ERROR "pp-cpp-comms added its lab inside another project's build")
endif()
foreach(_dep_test pp_common_test pp_crypto_test pp_mesh_types_test pp_amp_link_test pp-amp-lab-node pp_mesh_host_test
                  pp-mesh-lab-node pp_media_test pp_third_party_test)
  if(TARGET ${_dep_test})
    message(FATAL_ERROR
      "a dependency of pp-cpp-comms added its tests or lab (${_dep_test}) inside another project's build")
  endif()
endforeach()
if(NOT TARGET pp_capability_live_tests AND PP_COMMS_BUILD_TESTS)
  message(FATAL_ERROR "PP_COMMS_BUILD_TESTS=ON built no live tests")
endif()
foreach(_device_target pp_media SDL3::SDL3 Opus::opus)
  if(TARGET ${_device_target} OR NOT TARGET pp_media_types)
    message(FATAL_ERROR "live alone, headless, takes media's types and nothing for its devices (${_device_target})")
  endif()
endforeach()
foreach(_ours gtest zlibstatic)
  get_target_property(_src ${_ours} SOURCE_DIR)
  if(NOT _src MATCHES "/_deps/(googletest|zlib)-src")
    message(FATAL_ERROR "${_ours} is not this project's own (${_src}): pp-cpp-comms replaced it")
  endif()
endforeach()

add_executable(pp_comms_live_consumer main.cpp)
target_link_libraries(pp_comms_live_consumer PRIVATE pp_live_hub)
