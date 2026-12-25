
# The hub's tests (LiveSession and its engine handle on a fake engine port; LiveFrameChannel and its send port, with the
# hop's sealed-frame pin; LiveRelaySeat on the simulator's relay; the pair path's connect sequence, its Diag lines,
# recovery and key wait; the relay path's streams, liveness and recovery) and the simulator's own (live_sim_test, its
# fakes on the manual clock). Headless.
pp_comms_add_folder_tests(
  pp_live_hub
  pp_live_hub_test
  LINK_LIBS pp_live_testing pp_core_diagnostics pp_mesh_testing pp_crypto)
