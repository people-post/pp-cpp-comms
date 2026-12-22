# The peer RPC's tests: a request and its answer over real Amp stacks (the mesh's test harness).
pp_comms_add_folder_tests(
  pp_peer_rpc
  pp_peer_rpc_test
  LINK_LIBS pp_crypto pp_mesh_testing)
