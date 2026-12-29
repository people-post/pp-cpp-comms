# Messaging's own tests: its ports filled by test doubles (TestAccount.h, the mock relay clients).
pp_comms_add_folder_tests(
  pp_messaging
  pp_messaging_test
  LINK_LIBS pp_delivery_testing pp_conversation_testing pp_messaging_testing)

# Its decoders of bytes from outside (CS027).
pp_comms_add_fuzz_target(device_ask LINK pp_messaging)
pp_comms_add_fuzz_target(group_copy LINK pp_messaging)
