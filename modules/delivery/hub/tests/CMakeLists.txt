# The runtime's tests keep a profile's sessions and peers' cards in memory (the stores' testing doubles).
pp_browser_add_feature_folder_tests(pp_delivery_hub pp_delivery_hub_test
  LINK_LIBS
    pp_delivery_testing
    pp_core_people_testing
    pp_mesh_testing)
