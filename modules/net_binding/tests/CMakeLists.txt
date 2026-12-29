# The binding's tests: the transports over real Amp stacks (the mesh's test harness), their lanes' classes, the mesh
# owner's answers.
list(JOIN PP_CAPABILITY_BELOW_net_binding "," _below)
pp_comms_add_folder_tests(
  pp_net_binding
  pp_net_binding_test
  LINK_LIBS pp_crypto pp_core_base pp_mesh_testing pp_core_net_testing pp_delivery_testing pp_conversation_testing pp_messaging_testing pp_core_people_testing pp_content_testing pp_core_sockets
  # transport_source_rules_test reads the transports' sources, of this module and those below it alone.
  PRIVATE_DEFINITIONS PP_COMMS_MODULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../.." PP_COMMS_BELOW_NET_BINDING="${_below}")

# Its decoders of bytes from outside (CS027).
pp_comms_add_fuzz_target(peer_answer LINK pp_net_binding)
