# Opus, for media's audio engine and messaging's voice messages, in a GUI build only (cmake/PpComms.cmake): from
# pp-cpp-third-party at its pin (pp-specs cpp-source-layout CS020, programs/dependency-graph DG013), its module alone.
# curl and zlib are pp-cpp-core's to add, googletest pp-cpp-third-party's.
#
# Added once, under its standard name (CS015): a build that already has Opus (Opus::opus, or a plain opus target) keeps
# its own, and an OPUS_* option a consumer sets first is kept.
include_guard(GLOBAL)

if(NOT TARGET Opus::opus)
  pp_pin_make_available(pp-cpp-third-party FILES_ONLY)
  pp_pin_source_dir(pp-cpp-third-party _pp_comms_third_party)
  if(NOT EXISTS "${_pp_comms_third_party}/cmake/PpThirdPartyOpus.cmake")
    message(FATAL_ERROR "pp-cpp-comms: the build's pp-cpp-third-party (${_pp_comms_third_party}) has no Opus: pin "
                        "v1.3.0 or newer, or define Opus::opus first.")
  endif()
  include("${_pp_comms_third_party}/cmake/PpThirdPartyOpus.cmake")
  unset(_pp_comms_third_party)
endif()
