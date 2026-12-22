# The peer_rpc module: a protocol on a node's port (PeerPort, PeerPorts: the mesh's MeshPort in a product, Amp's in a
# harness) and one request and one answer on it (PeerRpc). Includes read "peer_rpc/…". It uses delivery's names, Amp and
# the mesh, nothing of the records above delivery: net_binding's transports ride it, and so may an app capability's own
# protocol.
pp_comms_module(peer_rpc)

if(NOT PP_HEADLESS)
  pp_comms_add_library(pp_peer_rpc
    SOURCES
      PeerPort.cpp
      PeerRpc.cpp
    PUBLIC_LIBS
      pp_delivery_types
      pp_mesh
      pp_amp_link)
  pp_add_test_subdirectory(tests)
endif()
