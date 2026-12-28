# The binding's tests: each port over the records' own objects, the call stack over all of them, and calls' bed of N
# devices with each one's group read through conversation's own rosters (records_group.h).
pp_comms_add_folder_tests(
  pp_calls_binding
  pp_calls_binding_test
  LINK_LIBS pp_calls_hub pp_calls_testing pp_conversation_testing pp_live_testing pp_mesh_testing pp_core_diagnostics
            pp_core_base pp_crypto)
