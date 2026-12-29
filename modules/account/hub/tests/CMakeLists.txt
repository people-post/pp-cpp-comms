pp_comms_add_folder_tests(pp_account_hub pp_account_hub_test
  LINK_LIBS
    pp_core_people_testing
    pp_core_net_testing
    pp_core_sockets)

# Its decoders of bytes from outside (CS027).
pp_comms_add_fuzz_target(saved_account LINK pp_account_hub MAX_LEN 16384)
