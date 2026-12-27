# AppHeaders.h: every header the app's screens may include (the `[app]` lists), for app_headers_test.cpp. Android's own
# header needs its platform's.
set(_app_headers "// Made from the interface.txt lists (messaging/hub/tests/CMakeLists.txt).\n#pragma once\n")
foreach(_module delivery account messaging)
  set(_list "${PP_CAPABILITY_SRC}/${_module}/interface.txt")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_list}")
  file(STRINGS "${_list}" _lines)
  set(_in_app FALSE)
  foreach(_line IN LISTS _lines)
    if(_line MATCHES "^\\[(.+)\\]$")
      string(COMPARE EQUAL "${CMAKE_MATCH_1}" "app" _in_app)
    elseif(_in_app AND _line MATCHES "^[A-Za-z].*\\.h$" AND NOT _line MATCHES "_Android\\.h$")
      string(APPEND _app_headers "#include \"${_module}/${_line}\"\n")
    endif()
  endforeach()
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/app_headers/AppHeaders.h" CONTENT "${_app_headers}" @ONLY)

pp_comms_add_folder_tests(
  pp_messaging_hub
  pp_messaging_hub_test
  LINK_LIBS pp_crypto pp_core_base pp_mesh_testing pp_core_net_testing pp_delivery_testing pp_conversation_testing pp_messaging_testing pp_core_people_testing pp_content_testing pp_core_sockets)
if(TARGET pp_messaging_hub_test)
  target_include_directories(pp_messaging_hub_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/app_headers")
endif()
