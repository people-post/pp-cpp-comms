# This repo's vendored code (third_party/): Opus, for media's audio (calls and voice messages). curl, zlib and
# googletest are pp-cpp-core's (cmake/PpCoreDependencies.cmake). An app that vendors its own Opus target keeps it.
include_guard(GLOBAL)

if(NOT TARGET Opus::opus AND NOT TARGET opus)
  set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
  set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
  set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
  add_subdirectory("${PP_COMMS_ROOT}/third_party/opus" "${CMAKE_BINARY_DIR}/third_party/opus" EXCLUDE_FROM_ALL)
endif()

if(NOT PP_HEADLESS AND UNIX AND NOT APPLE AND NOT ANDROID AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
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
