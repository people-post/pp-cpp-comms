pp_comms_add_folder_tests(
  pp_account
  pp_account_test)

# Its decoders of bytes from outside (CS027).
pp_comms_add_fuzz_target(contact_text LINK pp_account MAX_LEN 65536)
