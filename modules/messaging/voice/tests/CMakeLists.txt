pp_comms_add_folder_tests(
  pp_messaging_voice
  pp_messaging_voice_test
  PRIVATE_DEFINITIONS
    PP_MEDIA_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")

# Its decoders of bytes from outside (CS027).
pp_comms_add_fuzz_target(voice_file LINK pp_messaging_voice MAX_LEN 16384)
