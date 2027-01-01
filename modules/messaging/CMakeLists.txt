# The messaging module: chat on top of delivery — the inbox, its stores' ports, attachments, history and the
# conversations hub; voice messages. Includes read "messaging/…", namespace pp::messaging (cpp-source-layout CS001,
# CS006). It uses account, conversation, delivery, pricing, content and what is below them; its targets link only
# what they name (no pp_base / pp_feature bundles).
pp_comms_module(messaging)

# Built with the app only: its voice messages need Opus, which a GUI build brings; its stores are the app's, behind ports.
if(NOT PP_HEADLESS)
  pp_comms_add_library(pp_messaging
    SOURCES
      AttachmentCache.cpp
      ReadableFiles.cpp
      AttachmentDownloadPolicy.cpp
      AttachmentPlatform.cpp
      AttachmentLimits.cpp
      AttachmentPlaintextMemoryCache.cpp
      AttachmentSuppressionStore.cpp
      ChatAttachmentPrepare.cpp
      AtAiParser.cpp
      ChatBlobResponder.cpp
      ChatHistoryResponder.cpp
      RelayReceivePipeline.cpp
      ControlLaneHold.cpp
      ChatSyncLogic.cpp
      GroupE2ePayloadCodec.cpp
      MentionAlert.cpp
      MessageRowSteps.cpp
      SentCopy.cpp
      EditMessage.cpp
      CopyAsk.cpp
      FileAsk.cpp
      CardAsk.cpp
      CardAskGate.cpp
      CardShowGate.cpp
      CopyAnswerGate.cpp
      PeerLinkViews.cpp
      PeerUpdateMarks.cpp
      TranscriptAssembly.cpp
      ModelFacingJson.cpp
      PeerDisplayResolver.cpp
      GroupMentions.cpp
      AgentRouting.cpp
    PUBLIC_LIBS
      pp_delivery
      pp_conversation
      pp_content
      pp_core_people
      pp_core_net
      pp_core_error
      pp_core_crypto
      pp_crypto pp_core_base
      sodium)

  if(PP_BUILD_TESTS)
    # Messaging's stores in memory (thread prefs, mentions): test binaries only, never linked into the app.
    pp_comms_add_library(pp_messaging_testing
      SOURCES
        testing/InMemoryMessagingStores.cpp
      PUBLIC_LIBS
        pp_messaging
        pp_delivery_testing
        pp_conversation_testing)
  endif()
  pp_add_test_subdirectory(tests)

  # Voice messages: recording and playing a clip as Ogg Opus, and the touch-and-hold gesture. The microphone and the
  # speaker come through ports (IVoiceCaptureSource, IVoicePlaybackSink), which the app answers.
  pp_comms_add_library(pp_messaging_voice
    SOURCES
      voice/AudioContainerSniff.cpp
      voice/AudioFilePlayer.cpp
      voice/OggOpus.cpp
      voice/VoiceFile.cpp
      voice/VoicePlayer.cpp
      voice/VoiceRecorder.cpp
    PUBLIC_LIBS
      pp_core_base
      Opus::opus)
  # Sound-file attachments (MP3 ...) play through the system's player: AVAudioPlayer on Apple, MediaPlayer on
  # Android; elsewhere they open in the system's app. Their card's title, artist and cover come from the system's tag
  # reader (AVAsset / MediaMetadataRetriever); elsewhere the card shows the name and a placeholder.
  if(APPLE)
    target_sources(pp_messaging_voice PRIVATE voice/AudioFilePlayer_Darwin.mm voice/AudioFileTags_Darwin.mm)
    target_link_libraries(pp_messaging_voice PRIVATE "-framework AVFoundation" "-framework CoreMedia"
                                                     "-framework Foundation")
  elseif(ANDROID)
    target_sources(pp_messaging_voice PRIVATE voice/AudioFilePlayer_Android.cpp voice/AudioFileTags_Android.cpp
                                              voice/VoicePlatform_Android.cpp)
  else()
    target_sources(pp_messaging_voice PRIVATE voice/AudioFilePlayer_Default.cpp voice/AudioFileTags_Default.cpp)
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
    target_sources(pp_messaging_voice PRIVATE voice/VoiceSupport_Linux.cpp)
  else()
    target_sources(pp_messaging_voice PRIVATE voice/VoiceSupport_Default.cpp)
  endif()
  pp_add_test_subdirectory(voice/tests)

  # Chat attachments for any feature: the peer-direct blob request (its transport, `/pp/blob/1.0.0`, is
  # net_binding's), sending one (a direct push raced with the server upload, staging and resume:
  # AttachmentClient), fetching one (pending → peer → server: AttachmentFetch), background fetch + decrypt
  # (AttachmentFetchWorkflow), and the content store binding (AttachmentContent). Sealing, relay files, the
  # large-transfer lanes and the transfer metric are content's.
  pp_comms_add_library(pp_messaging_attachments
    SOURCES
      attachments/AttachmentClient.cpp
      attachments/AttachmentContent.cpp
      attachments/AttachmentFetch.cpp
      attachments/AttachmentFetchWorkflow.cpp
      attachments/ChatBlobRequest.cpp
      attachments/FileCopies.cpp
      attachments/FileSendRule.cpp
      attachments/HolderFetch.cpp
      attachments/FileOffers.cpp
      attachments/FileAskAnswerer.cpp
      attachments/OutgoingAttachmentStore.cpp
      attachments/SentRelayFile.cpp
    PUBLIC_LIBS
      pp_messaging
      pp_messaging_voice
      pp_core_people
      pp_core_net
      pp_content
      pp_core_crypto
      pp_core_diagnostics
      pp_core_runtime
      pp_mesh
      pp_amp_link)
  pp_add_test_subdirectory(attachments/tests)

  # The conversations hub and what it runs: the inbox, routing, chat sync and history from peers, the delivery
  # orchestration and the records' network it owns (RecordsNetwork, which its network owner builds: HubNetworkOwner),
  # contact actions, the facade the app and its probes use, and the profile's data and runtimes.
  pp_comms_add_library(pp_messaging_hub
    SOURCES
      hub/ChatFiles.cpp
      hub/ChatSyncWorkflow.cpp
      hub/ContactActionDispatcher.cpp
      hub/InboxController.cpp
      hub/MessageRouter.cpp
      hub/ConversationsHub.cpp
      hub/MessagingContactsPorts.cpp
      hub/ConversationsFacade.cpp
      hub/MessagingCompatPorts.cpp
      hub/LateCopies.cpp
      hub/OwedCopies.cpp
      hub/MeshDeliveryOrchestrator.cpp
      hub/QueuedResend.cpp
      hub/RecordsNetwork.cpp
      hub/ProfileData.cpp
      hub/RelayOwnerPay.cpp
      hub/SessionRuntimes.cpp
    PUBLIC_LIBS
      pp_account_hub
      pp_conversation_hub
      pp_delivery_hub
      pp_core_net_registration
      pp_core_people_peers
      pp_messaging_attachments
      pp_delivery
      pp_core_crypto
      pp_messaging
      pp_content
      pp_pricing
      pp_amp_link
      pp_mesh
      pp_core_net
      pp_core_people
      pp_core_runtime
      pp_core_runtime_app)
  pp_add_test_subdirectory(hub/tests)
endif()
