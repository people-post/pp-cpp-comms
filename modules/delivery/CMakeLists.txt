# The delivery module: pairwise and public E2E sessions, envelopes and their codecs, the control lane, the outbox, the
# relay's message client, a received envelope's sender check and copy, and the records they carry (messages, channels, a
# direct chat's target, in types/) with the narrow ports it keeps them through (the threads are the conversation's); its
# runtime in hub/. Messaging and realtime both ride it. Includes read "delivery/…", namespace pp::delivery
# (cpp-source-layout CS001, CS006). It uses content, people, net and the base below them.
pp_comms_module(delivery)

# Its vocabulary: the records and their DTOs (chat payloads, relay envelopes, the message rows and chat targets ports).
add_library(pp_delivery_types STATIC
  types/IPeerSessionStore.cpp
  types/ChatPayloadTypes.cpp
  types/MessagingJson.cpp
  types/RelayStreamKey.cpp
  types/SystemControl.cpp
  types/MessageKinds.cpp
  types/NodeRelayLines.cpp)
target_include_directories(pp_delivery_types PUBLIC ${PP_CAPABILITY_SRC})
target_link_libraries(pp_delivery_types PUBLIC pp_core_base pp_core_people_types pp_content_types)
pp_comms_apply_warnings(pp_delivery_types)
pp_add_test_subdirectory(types/tests)

# Built with the app only (no headless build uses it yet); its stores are the app's, behind ports.
if(NOT PP_HEADLESS)
  # Sessions (key derivation, AAD, PSK bundles and fingerprints, auto key establishment), envelopes and their signing,
  # the record payload codecs, the control lane's envelopes, the relay's message client, a received envelope's sender
  # check and copy (InboundSender, InboundCopy); and getting an envelope to a peer — the mesh transport for direct chat
  # (`/pp/chat/…`), account cards over the mesh, relays over Amp, and the send path (routes, outbox, retries, the
  # control lane, grants, recipients' relays, our inbox polls).
  pp_comms_add_library(pp_delivery
    SOURCES
      AutoKeyEstablishment.cpp
      CanonicalAad.cpp
      PskBundleCodec.cpp
      PskFingerprint.cpp
      SessionKeyDeriver.cpp
      BackendClientSet.cpp
      ChatPayloadCodec.cpp
      ChatPayloadValidator.cpp
      ControlLaneEnvelope.cpp
      DeliveryNotice.cpp
      DirectChatTargetFromContact.cpp
      E2ePublicSessionLogic.cpp
      E2eRelayPayloadCodec.cpp
      EnvelopeSigner.cpp
      AmpRelayIdentity.cpp
      OurNodeRelays.cpp
      RelayMailboxClient.cpp
      InboundCopy.cpp
      InboundSender.cpp
      OurRelaysDirectory.cpp
      OutboundMessage.cpp
      PairwiseFanoutLogic.cpp
      PeerRequestAuth.cpp
      PskRotateCodec.cpp
      RecentPeerWarmth.cpp
      RelayGrantNotice.cpp
      RelayInviteFact.cpp
      RelayPayLines.cpp
      DeviceFeaturesNotice.cpp
      RelayHealth.cpp
      RelaySendCoordinator.cpp
      RelayMessageSignPayload.cpp
      RelayWirePayload.cpp
      PeerSessions.cpp
      TextSpans.cpp
      TypedSigning.cpp
      PeerPort.cpp
      PeerRpc.cpp
      AmpLane.cpp
      MeshAudience.cpp
      AmpDirectChatTransport.cpp
      AmpRelayTransport.cpp
      AmpRelayLinks.cpp
      AmpStoreChannel.cpp
      AmpRelayWatch.cpp
      AmpAccountCardTransport.cpp
      AccountCardService.cpp
      DeliveryOutbox.cpp
      DeliveryRowMark.cpp
      E2ePublicSessionKeys.cpp
      ControlLane.cpp
      RelayGrantCoordinator.cpp
      RelayInboxCoordinator.cpp
      RecipientRelays.cpp
    PUBLIC_LIBS
      pp_delivery_types
      pp_core_people_peers
      pp_core_people
      pp_core_net
      pp_core_error
      pp_core_crypto
      pp_core_runtime
      pp_crypto pp_core_base
      pp_mesh
      pp_amp_link
      sodium)
  # The lane map names every lane, and a lane added without a class fails the build whatever the warning options.
  if(MSVC)
    set_source_files_properties(AmpLane.cpp PROPERTIES COMPILE_OPTIONS "/we4062")
  else()
    set_source_files_properties(AmpLane.cpp PROPERTIES COMPILE_OPTIONS "-Werror=switch")
  endif()

  if(PP_BUILD_TESTS)
    # Mock relay and peer-history clients and delivery's stores in memory: test binaries only, never linked into the app.
    pp_comms_add_library(pp_delivery_testing
      SOURCES
        testing/InMemoryDeliveryStores.cpp
        testing/MockRelayClients.cpp
      PUBLIC_LIBS
        pp_delivery)
  endif()
  pp_add_test_subdirectory(tests)

  # Its runtime, composed here rather than in messaging's hub: relay access (RelayAccess: the backend's clients, the
  # relays this account uses and their identity pins, My relays, node relays and their invites, the push bindings on
  # them), the sends and inboxes (DeliveryHost), reaching peers directly (PeerAccess, PeerWarmMarks) and the status
  # line's state (LinkStatus). The account's registrations are account's, asked through AccountRegistrations.
  pp_comms_add_library(pp_delivery_hub
    SOURCES
      hub/DeliveryHost.cpp
      hub/LinkStatus.cpp
      hub/MyRelaysWorkflow.cpp
      hub/NodeRelaysWorkflow.cpp
      hub/NodeRelayAccess.cpp
      hub/NodeRelayPayments.cpp
      hub/RelayInvites.cpp
      hub/PeerAccess.cpp
      hub/PeerWarmMarks.cpp
      hub/RelayAccess.cpp
      hub/PushDeviceCoordinator.cpp
    PUBLIC_LIBS
      pp_delivery
      pp_core_net
      pp_core_people
      pp_core_error
      pp_core_runtime)
  pp_add_test_subdirectory(hub/tests)
endif()
