# The lab's node (tools/lab/README.md). Built with PP_COMMS_BUILD_LAB; the lab's container runs it in network
# namespaces.
add_executable(pp-comms-lab-node CommsLabNode.cpp CommsLabLive.cpp CommsLabAudio.cpp)
target_include_directories(pp-comms-lab-node PRIVATE ${PP_COMMS_ROOT}/modules)
target_link_libraries(pp-comms-lab-node PRIVATE pp_calls_hub pp_calls_binding pp_calls_testing pp_live_testing pp_conversation_testing
                                                pp_media_testing pp_core_base)
pp_comms_apply_warnings(pp-comms-lab-node)
