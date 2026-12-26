# The calls_binding module: calls' own ports bound to the records, the one module that knows both (pp-specs
# programs/dependency-graph DG011). It turns the one's words into the other's and holds no rule: not of a call, and not of
# money (pricing's). It uses calls' vocabulary and ports, never calls' hub/. The app links it beside pp_calls_hub; nothing in
# comms uses it. Includes read "calls_binding/…".
pp_comms_module(calls_binding)

if(NOT PP_HEADLESS)
  pp_comms_add_library(pp_calls_binding
    SOURCES
      CallBilling.cpp
      CallChats.cpp
      CallControlFamily.cpp
      CallDelivery.cpp
      CallMessages.cpp
      CallWords.cpp
    PUBLIC_LIBS
      pp_calls
      pp_pricing
      pp_delivery_types
      pp_conversation_types)
  # A word added to one side and not turned into the other's fails the build whatever the warning options.
  if(MSVC)
    set_source_files_properties(CallWords.cpp PROPERTIES COMPILE_OPTIONS "/we4062")
  else()
    set_source_files_properties(CallWords.cpp PROPERTIES COMPILE_OPTIONS "-Werror=switch")
  endif()
  pp_add_test_subdirectory(tests)
endif()
