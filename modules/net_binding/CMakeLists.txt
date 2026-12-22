# The net_binding module: the records' ports bound to Amp and the mesh, the one module that includes them for the
# records. Includes read "net_binding/…". It uses messaging, peer_rpc, delivery and what is below them; nothing in comms uses it.
pp_comms_module(net_binding)

if(NOT PP_HEADLESS)
  pp_comms_add_library(pp_net_binding
    SOURCES
      AmpLane.cpp
      MeshAudience.cpp
      AmpDirectChatTransport.cpp
      AmpRelayTransport.cpp
      AmpRelayLinks.cpp
      AmpStoreChannel.cpp
      AmpRelayWatch.cpp
      AmpAccountCardTransport.cpp
      PeerAccess.cpp
      PeerWarmMarks.cpp
      AmpChatBlobTransport.cpp
      AmpChatHistoryTransport.cpp
      PeerTransports.cpp
      MessagingShellPorts.cpp
      MeshRecordsNetwork.cpp
      HubMeshOwner.cpp
    PUBLIC_LIBS
      pp_peer_rpc
      pp_messaging_hub
      pp_messaging_attachments
      pp_mesh
      pp_amp_link)
  # The old include paths of what moved here (compat/: forwarding headers, deprecated), for its linkers only.
  target_include_directories(pp_net_binding PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/compat)
  # The lane map names every lane, and a lane added without a class fails the build whatever the warning options.
  if(MSVC)
    set_source_files_properties(AmpLane.cpp PROPERTIES COMPILE_OPTIONS "/we4062")
  else()
    set_source_files_properties(AmpLane.cpp PROPERTIES COMPILE_OPTIONS "-Werror=switch")
  endif()
  pp_add_test_subdirectory(tests)
endif()
