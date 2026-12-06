pp_browser_add_lib_folder_tests(
  pp_messaging_voice
  pp_messaging_voice_test
  PRIVATE_DEFINITIONS
    PP_BROWSER_MEDIA_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
pp_dude_module_reads_pbr(pp_messaging_voice_test)
