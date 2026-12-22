# The net_binding module: the records' ports bound to Amp and the mesh, the one module that includes them for the
# records. Includes read "net_binding/…". It uses messaging, delivery and what is below them; nothing in comms uses it.
pp_comms_module(net_binding)

if(NOT PP_HEADLESS)
  pp_comms_add_library(pp_net_binding
    SOURCES
      AmpChatBlobTransport.cpp
      AmpChatHistoryTransport.cpp
      PeerTransports.cpp
      MessagingShellPorts.cpp
      MeshRecordsNetwork.cpp
    PUBLIC_LIBS
      pp_messaging_hub
      pp_messaging_attachments
      pp_mesh
      pp_amp_link)
  pp_add_test_subdirectory(tests)
endif()
