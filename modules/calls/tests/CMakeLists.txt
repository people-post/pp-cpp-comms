# Calls' own tests: the vocabulary, control codec, stores' ports (on its in-memory stores) and the pure hop / migration
# logic.
pp_browser_add_lib_folder_tests(
  pp_calls
  pp_calls_test
  LINK_LIBS pp_calls_testing)
