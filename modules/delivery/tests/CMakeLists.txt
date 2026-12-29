# Delivery's own tests: sessions, envelopes, codecs and the relay client, their ports filled by test doubles; the relay
# sign vectors the relay copies (relay_sign_vectors.json), with the envelope's and the peer requests'; and the
# transports over real Amp stacks, through the mesh's test harness. Relay grant v2's vectors (§ 2.4) are pp-cpp-core's
# (people).
pp_comms_add_folder_tests(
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

# Its decoders of bytes from outside (CS027).
pp_comms_add_fuzz_target(relay_envelope LINK pp_delivery MAX_LEN 32768)
pp_comms_add_fuzz_target(peer_request LINK pp_delivery MAX_LEN 32768)
pp_comms_add_fuzz_target(chat_history_answer LINK pp_delivery MAX_LEN 32768)
pp_comms_add_fuzz_target(chat_payload LINK pp_delivery)
pp_comms_add_fuzz_target(system_notice LINK pp_delivery MAX_LEN 32768)
pp_comms_add_fuzz_target(psk_bundle LINK pp_delivery)
pp_comms_add_fuzz_target(relay_answer LINK pp_delivery pp_delivery_testing pp_core_net_testing MAX_LEN 32768)
