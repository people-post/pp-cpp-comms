# Delivery's own tests: sessions, envelopes, codecs and the relay client, their ports filled by test doubles; the relay
# sign vectors the relay copies (relay_sign_vectors.json, multi-relay MR007), with the envelope's and the peer
# requests' (release-compatibility SIGNED_FORMATS § 2.1, § 2.7); and the transports over real Amp stacks, through the
# mesh's test harness. Relay grant v2's vectors (§ 2.4) are pp-cpp-core's (people).
pp_browser_add_lib_folder_tests(
  pp_delivery
  pp_delivery_test
  LINK_LIBS
    pp_delivery_testing
    pp_core_sockets
    pp_mesh_testing
    pp_core_net_testing
    pp_core_people_testing
  PRIVATE_DEFINITIONS
    PP_RELAY_SIGN_VECTORS_PATH="${PP_SPECS_VECTORS_DIR}/relay_sign_vectors.json"
    PP_ENVELOPE_VECTORS_PATH="${PP_SPECS_VECTORS_DIR}/envelope_vectors.json"
    PP_PEER_REQUEST_VECTORS_PATH="${PP_SPECS_VECTORS_DIR}/peer_request_vectors.json")
