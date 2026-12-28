# The hub's tests: units, the call stack composed over loopback Amp stacks (two or more sides, calls' in-memory stores in
# place of the app's SQLite ones and its fakes for what it asks of the records), the membership bed (membership-convergence
# MC006: N devices on one group call, testing/call_group_bed.h), and the paths on live's deterministic simulator
# (pp_live_testing, live-sessions S2) with their golden traces in live_traces/ (PP_UPDATE_LIVE_TRACES=1 rewrites them).
pp_comms_add_folder_tests(pp_calls_hub pp_calls_hub_test
  PRIVATE_DEFINITIONS PP_LIVE_TRACES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/live_traces"
  # The bed's larger seeded set: run by `ctest -L membership-full`, left out of CI.
  LABELLED_FILTER "SeedsFull/*"
  LABEL membership-full
  LINK_LIBS pp_core_diagnostics pp_crypto pp_core_base pp_mesh_testing pp_calls_testing pp_live_testing)
