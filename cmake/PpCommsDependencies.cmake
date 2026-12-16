# This repo's vendored code (third_party/): Opus 1.5.2, for media's audio (calls and voice messages), this repo's own
# (pp-specs cpp-source-layout CS020), in a GUI build only (cmake/PpComms.cmake). curl and zlib are pp-cpp-core's,
# googletest pp-cpp-third-party's.
#
# Added once, under its standard name (CS015): a build that already has Opus (Opus::opus, or a plain opus target) keeps
# its own. Its options are defaults, plain variables its option() honours (CMP0077, CMP0126 NEW), so a consumer that
# sets one before adding this repo keeps its value; none is forced into the cache.
include_guard(GLOBAL)

if(NOT TARGET Opus::opus AND NOT TARGET opus)
  set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
  set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)
  # The vendored tree has no .git for Opus to describe its version from: say it (upstream v1.5.2, byte for byte), as
  # an upstream release tarball's package_version would. Move it with third_party/opus and its UPSTREAM.json entry.
  if(NOT DEFINED OPUS_PACKAGE_VERSION)
    set(OPUS_PACKAGE_VERSION 1.5.2)
  endif()
  foreach(_pp_opt OPUS_BUILD_TESTING OPUS_BUILD_PROGRAMS OPUS_INSTALL_PKG_CONFIG_MODULE
                  OPUS_INSTALL_CMAKE_CONFIG_MODULE)
    if(NOT DEFINED ${_pp_opt})
      set(${_pp_opt} OFF)
    endif()
  endforeach()
  add_subdirectory("${PP_COMMS_ROOT}/third_party/opus" "${CMAKE_CURRENT_BINARY_DIR}/third_party/opus" EXCLUDE_FROM_ALL)
endif()
if(NOT TARGET Opus::opus)
  add_library(Opus::opus ALIAS opus)
endif()

if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(PP_SDL_PULSE QUIET libpulse)
    pkg_check_modules(PP_SDL_ALSA QUIET alsa)
  endif()
  if(NOT PP_SDL_PULSE_FOUND OR NOT PP_SDL_ALSA_FOUND)
    message(WARNING
      "Linux calls need PulseAudio + ALSA development packages for a real microphone and speaker; without them SDL "
      "falls back to dummy audio. Debian/Ubuntu: sudo apt install libpulse-dev libasound2-dev")
  endif()
endif()
