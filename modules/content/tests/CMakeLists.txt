pp_comms_add_folder_tests(
  pp_content
  pp_content_test
  LINK_LIBS pp_content_testing pp_core_net_testing pp_core_sockets)

# Its decoders of bytes from outside (CS027).
pp_comms_add_fuzz_target(file_link LINK pp_content)
