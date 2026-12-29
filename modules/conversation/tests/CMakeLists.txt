pp_comms_add_folder_tests(
  pp_conversation_testing
  pp_conversation_test
  PRIVATE_DEFINITIONS
    PP_GROUP_ROSTER_VECTORS_PATH="${PP_SPECS_VECTORS_DIR}/group_roster_vectors.json")

# Its decoders of bytes from outside (CS027).
pp_comms_add_fuzz_target(group_event LINK pp_conversation)
pp_comms_add_fuzz_target(group_join LINK pp_conversation)
pp_comms_add_fuzz_target(group_roster LINK pp_conversation MAX_LEN 65536)
pp_comms_add_fuzz_target(group_picture LINK pp_conversation)
