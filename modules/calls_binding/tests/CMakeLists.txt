# The binding's tests: each port over the records' own objects, the call stack over all of them, and the membership bed
# (membership-convergence MC006): N devices' call stacks, each reading its group through conversation's own rosters.
pp_comms_add_folder_tests(
  pp_calls_binding
  pp_calls_binding_test
  # The bed's larger seeded set: run by `ctest -L membership-full`, left out of CI.
  LABELLED_FILTER "SeedsFull/*"
  LABEL membership-full
  LINK_LIBS pp_calls_hub pp_calls_testing pp_conversation_testing pp_live_testing pp_mesh_testing pp_core_diagnostics
            pp_core_base pp_crypto)
