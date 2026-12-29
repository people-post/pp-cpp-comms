pp_comms_add_folder_tests(
  pp_pricing
  pp_pricing_test
  LINK_LIBS
    pp_core_people)

# Its decoders of bytes from outside (CS027).
pp_comms_add_fuzz_target(billing_notice LINK pp_pricing pp_delivery)
