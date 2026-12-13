# Sanitizer builds of this repo: -DPP_SANITIZE=address,undefined (any -fsanitize= list; GCC or Clang, not MSVC). Its
# own builds only (top level): inside another project the sanitizers are that project's to choose.
#
# Loaded after project() and before the pins, so every library fetched after it (pp-cpp-*, third-party code) is
# instrumented too: a use-after-free between comms and a library shows on both sides.
#
# UB stops the test that hit it (-fno-sanitize-recover); an ASan report always does. CI's `sanitizers` job runs ctest
# on this build; docs/BUILD.md § Sanitizer builds says how to run it locally.

set(PP_SANITIZE "" CACHE STRING "Sanitizers to build with, e.g. address,undefined (empty: none)")

function(pp_comms_configure_sanitizers)
  if(PP_SANITIZE STREQUAL "")
    return()
  endif()
  if(MSVC)
    message(FATAL_ERROR "PP_SANITIZE is for GCC and Clang builds")
  endif()
  set(flags "-fsanitize=${PP_SANITIZE}" -fno-omit-frame-pointer)
  if(PP_SANITIZE MATCHES "undefined")
    list(APPEND flags -fno-sanitize-recover=undefined)
  endif()
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Code outside this repo whose reports are with its owner (sanitizer-ignorelist.txt says what, and until when).
    list(APPEND flags "-fsanitize-ignorelist=${CMAKE_CURRENT_FUNCTION_LIST_DIR}/sanitizer-ignorelist.txt")
  else()
    message(STATUS "pp-cpp-comms: sanitizer-ignorelist.txt is Clang only: GCC also reports the entries it lists")
  endif()
  add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:${flags}>")
  add_link_options("-fsanitize=${PP_SANITIZE}")
  message(STATUS "pp-cpp-comms: sanitizers ${PP_SANITIZE} (every target from here on, libraries included)")
endfunction()

pp_comms_configure_sanitizers()
