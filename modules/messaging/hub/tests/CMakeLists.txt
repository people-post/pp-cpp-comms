pp_comms_add_folder_tests(
  pp_messaging_hub
  pp_messaging_hub_test
  LINK_LIBS pp_crypto pp_core_base pp_mesh_testing pp_core_net_testing pp_delivery_testing pp_conversation_testing pp_messaging_testing pp_core_people_testing pp_content_testing pp_core_sockets
  # transport_source_rules_test reads the transports' sources.
  PRIVATE_DEFINITIONS PP_COMMS_MODULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../..")
