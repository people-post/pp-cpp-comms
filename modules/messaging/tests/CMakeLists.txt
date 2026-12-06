# Messaging's own tests: its ports filled by test doubles (TestAccount.h, the mock relay clients).
pp_browser_add_lib_folder_tests(
  pp_messaging
  pp_messaging_test
  LINK_LIBS pp_delivery_testing pp_conversation_testing pp_messaging_testing)
