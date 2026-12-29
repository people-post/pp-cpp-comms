# The helpers a module's CMakeLists.txt builds with (modules/<name>/, includes "<name>/…", namespace pp::<name>;
# pp-specs cpp-source-layout CS001, CS006). Its targets link only what they name, and read core's names and the
# modules below them through their own <name>/types/Names.h, never an app's bridge.
include_guard(GLOBAL)
include(GoogleTest)
include(PpCoreCapability) # PP_CORE_ROOT, for the tests' private_tmp.sh
include(PpCoreTesting) # pp_add_test_subdirectory, pp_capability_add_test

# Warnings as errors on this repo's own targets: the shared PP_WARNINGS_AS_ERRORS when the build set one, else on only
# as the top-level project, so a consumer's newer compiler does not fail on these modules' warnings (pp-specs
# cpp-source-layout CS014).
if(DEFINED PP_WARNINGS_AS_ERRORS)
  set(_pp_comms_werror_default ${PP_WARNINGS_AS_ERRORS})
else()
  set(_pp_comms_werror_default ${PROJECT_IS_TOP_LEVEL})
endif()
option(PP_COMMS_WARNINGS_AS_ERRORS "Treat compiler warnings as errors for pp-cpp-comms' targets"
       ${_pp_comms_werror_default})

# Start of a module's CMakeLists.txt: its name (the CTest label `capability:<name>`) and its include root, modules/.
macro(pp_comms_module name)
  set(PP_CAPABILITY ${name})
  get_filename_component(PP_CAPABILITY_SRC "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
  set(PP_MODULE ${name})
endmacro()

function(pp_comms_apply_warnings target)
  get_target_property(_pp_type ${target} TYPE)
  if(_pp_type STREQUAL "INTERFACE_LIBRARY")
    return()
  endif()
  if(MSVC)
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(${target} PRIVATE /W4 /wd4100 /wd4458)
    if(PP_COMMS_WARNINGS_AS_ERRORS)
      target_compile_options(${target} PRIVATE /WX)
    endif()
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU|AppleClang")
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter)
    if(PP_COMMS_WARNINGS_AS_ERRORS)
      target_compile_options(${target} PRIVATE -Werror)
    endif()
  endif()
endfunction()

# A module's static library: its include root is modules/, and it links pp-cpp-core's base and what it names.
function(pp_comms_add_library target)
  cmake_parse_arguments(ARG "" "" "SOURCES;PUBLIC_LIBS;PRIVATE_LIBS" ${ARGN})
  add_library(${target} STATIC ${ARG_SOURCES})
  target_include_directories(${target} PUBLIC ${PP_CAPABILITY_SRC})
  target_link_libraries(${target} PUBLIC pp_core_base ${ARG_PUBLIC_LIBS})
  if(ARG_PRIVATE_LIBS)
    target_link_libraries(${target} PRIVATE ${ARG_PRIVATE_LIBS})
  endif()
  # What its sources need on Windows, on the target rather than the directory (CS018): no windows.h min/max macros
  # (its headers use std::min), and UTF-8 sources (without /utf-8, MSVC on a non-English Windows reads them in the
  # local code page: C4819).
  if(WIN32)
    target_compile_definitions(${target} PUBLIC NOMINMAX)
  endif()
  if(MSVC)
    target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>")
  endif()
  pp_comms_apply_warnings(${target})
endfunction()

# A test executable registered with CTest, labelled `capability:<name>` and part of pp_capability_<name>_tests.
function(pp_comms_add_gtest target)
  set(_pp_labels "")
  if(PP_CAPABILITY)
    set(_pp_labels PROPERTIES LABELS "capability:${PP_CAPABILITY}")
    pp_capability_add_test(${target})
  endif()
  if(NOT WIN32 AND NOT CMAKE_CROSSCOMPILING)
    set_property(TARGET ${target} PROPERTY CROSSCOMPILING_EMULATOR "${PP_CORE_ROOT}/scripts/test/private_tmp.sh")
  endif()
  gtest_discover_tests(${target} DISCOVERY_MODE PRE_TEST ${_pp_labels})
endfunction()

# A tests/ folder: its *_test.cpp in one executable over the module's library and what it names. Built with this
# repo's tests on (PP_COMMS_BUILD_TESTS: on as the top-level project, off inside another project's build and in an
# app's, which still gets the modules' testing/ kits with its PP_BUILD_TESTS).
function(pp_comms_add_folder_tests lib_target test_target)
  cmake_parse_arguments(ARG "" "" "EXTRA_SOURCES;PRIVATE_DEFINITIONS;LINK_LIBS" ${ARGN})
  if(NOT PP_BUILD_TESTS OR NOT PP_COMMS_BUILD_TESTS)
    return()
  endif()
  file(GLOB _test_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*_test.cpp")
  if(NOT _test_sources)
    return()
  endif()
  add_executable(${test_target} ${_test_sources} ${ARG_EXTRA_SOURCES})
  target_include_directories(${test_target} PRIVATE ${PP_CAPABILITY_SRC})
  target_link_libraries(${test_target} PRIVATE GTest::gtest GTest::gtest_main ${lib_target} pp_core_base
                                               ${ARG_LINK_LIBS})
  if(ARG_PRIVATE_DEFINITIONS)
    target_compile_definitions(${test_target} PRIVATE ${ARG_PRIVATE_DEFINITIONS})
  endif()
  pp_comms_apply_warnings(${test_target})
  pp_comms_add_gtest(${test_target})
endfunction()

# A fuzz target of a module's decoder of outside bytes (pp-specs cpp-source-layout CS027; docs/BUILD.md § Fuzz targets),
# from that folder's tests/CMakeLists.txt: target pp_comms_fuzz_<kind>, source fuzz/<kind>_fuzz.cpp, seeds fuzz/<kind>/.
# Built by pp-cpp-common's pp_fuzz_target(): libFuzzer in the fuzz build (-DPP_FUZZ=ON), a replay of the seeds in every
# other.
#
#   pp_comms_add_fuzz_target(<kind> LINK <targets...> [MAX_LEN <bytes>])   # MAX_LEN: as in pp_fuzz_target()
function(pp_comms_add_fuzz_target kind)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "" "MAX_LEN" "LINK")
  if(ARG_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR "pp_comms_add_fuzz_target(${kind}): unknown arguments ${ARG_UNPARSED_ARGUMENTS}")
  endif()
  if(NOT PP_BUILD_TESTS OR NOT PP_COMMS_BUILD_TESTS)
    return()
  endif()
  set(_max_len "")
  if(ARG_MAX_LEN)
    set(_max_len MAX_LEN ${ARG_MAX_LEN})
  endif()
  set(_name pp_comms_fuzz_${kind})
  pp_fuzz_target(${_name} SOURCES fuzz/${kind}_fuzz.cpp LINK ${ARG_LINK} SEEDS fuzz/${kind} ${_max_len})
  target_include_directories(${_name} PRIVATE ${PP_CAPABILITY_SRC})
  pp_comms_apply_warnings(${_name})
endfunction()
