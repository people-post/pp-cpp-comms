# The legs on the mesh (transport/): the leg / compose tests drive real Amp stacks through the mesh's test harness.
pp_comms_add_folder_tests(pp_live_transport pp_live_transport_test
  LINK_LIBS pp_mesh pp_mesh_testing pp_core_people pp_crypto pp_core_net)
