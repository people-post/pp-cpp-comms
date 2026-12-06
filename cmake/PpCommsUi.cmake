# pp-cpp-ui's SDL3, for media's devices (not built headless). An app that builds pp-cpp-ui itself has added it
# already (its pp_ui targets exist); this repo's own build fetches it at its pin.
include_guard(GLOBAL)

if(NOT TARGET pp_ui_core)
  set(PP_UI_BUILD_TESTS OFF CACHE BOOL "Build pp-cpp-ui standalone tests" FORCE)
  set(UI_TESTS OFF CACHE BOOL "Build UI engine unit tests" FORCE)
  set(PP_UI_WARNINGS_AS_ERRORS ${PP_WARNINGS_AS_ERRORS})
  set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
  set(FT_REQUIRE_BROTLI OFF CACHE BOOL "" FORCE)
  pp_pin_make_available(pp-cpp-ui)
endif()
if(NOT PP_UI_SDL3_TARGET)
  message(FATAL_ERROR "pp-cpp-ui did not export PP_UI_SDL3_TARGET")
endif()
