# Add people-post/pp-cpp-media (namespace pp::media, includes media/…): the devices, codecs and media engine live and
# calls run on, and voice_binding's microphone and speaker. Targets: pp_media, pp_media_types (headers: all a headless
# build takes) and pp_media_testing (devices that fail on request, emulated phones; for tests).
#
# At its pin (cmake/PpPins.cmake; PP_CPP_MEDIA_GIT_TAG), a local checkout (PP_CPP_MEDIA_SOURCE_DIR) or a sibling
# (PP_SIBLINGS_DIR). Loaded by pp_comms_add_modules() (cmake/PpComms.cmake) for the modules that build on it, after
# pp-cpp-common and pp-cpp-mesh-types, which media takes from here. It adds SDL3 (pp-cpp-sdl's) and Opus itself, or
# takes the build's.
include_guard(GLOBAL)

if(NOT TARGET pp_media_types)
  # Plain variables, which its option()s honour (CMP0077), in this scope only; one a build set itself is kept. Its own
  # tests are off inside this build by its default (CS014); its kit comes with this build's testing/ kits.
  if(NOT DEFINED PP_MEDIA_TYPES_ONLY)
    set(PP_MEDIA_TYPES_ONLY ${PP_HEADLESS})
  endif()
  if(NOT DEFINED PP_MEDIA_TESTING)
    set(PP_MEDIA_TESTING ${PP_BUILD_TESTS})
  endif()
  if(PROJECT_IS_TOP_LEVEL AND NOT DEFINED PP_MEDIA_WARNINGS_AS_ERRORS)
    set(PP_MEDIA_WARNINGS_AS_ERRORS ${PP_COMMS_WARNINGS_AS_ERRORS})
  endif()
  pp_pin_make_available(pp-cpp-media)
endif()

if(NOT TARGET pp_media_types)
  message(FATAL_ERROR "pp-cpp-media did not define target pp_media_types")
endif()
if(NOT PP_HEADLESS AND NOT TARGET pp_media)
  message(FATAL_ERROR "pp-cpp-comms: the build's pp-cpp-media has its types alone (PP_MEDIA_TYPES_ONLY), and calls and "
                      "voice messages need its engine: turn that off, or build with PP_HEADLESS")
endif()
