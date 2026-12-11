# pp-cpp-sdl's SDL3, for media's devices (not built headless; pp-specs cpp-source-layout CS022: SDL is included only at
# media's device backend). A build that added pp-cpp-sdl already (an app, or pp-cpp-ui) keeps it, with the SDL options it
# set; any other SDL3 is refused, since it would lack pp's patches. Otherwise this repo's own build fetches it at its pin,
# with pp-cpp-sdl's defaults (camera and audio on).
include_guard(GLOBAL)

if(TARGET SDL3::SDL3)
  get_target_property(_pp_comms_sdl SDL3::SDL3 ALIASED_TARGET)
  if(NOT _pp_comms_sdl)
    set(_pp_comms_sdl SDL3::SDL3)
  endif()
  get_target_property(_pp_comms_sdl_src ${_pp_comms_sdl} SOURCE_DIR)
  if(NOT EXISTS "${_pp_comms_sdl_src}/../docs/PATCHES.md")
    message(FATAL_ERROR "pp-cpp-comms: the build already has an SDL3 (from ${_pp_comms_sdl_src}) that is not "
                        "pp-cpp-sdl's. Media's devices need pp's SDL: add pp-cpp-sdl instead, with SDL's options set "
                        "first.")
  endif()
  message(STATUS "pp-cpp-comms: using the build's pp-cpp-sdl")
  unset(_pp_comms_sdl)
  unset(_pp_comms_sdl_src)
else()
  pp_pin_make_available(pp-cpp-sdl)
endif()
