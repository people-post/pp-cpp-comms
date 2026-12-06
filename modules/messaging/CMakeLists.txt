# The messaging module (projects/capability-repos CR008, CR020, CR022, CR030): chat on top of delivery — the inbox,
# its stores' ports, attachments, history and the conversations hub; voice messages. Includes read "messaging/…",
# namespace pp::messaging (cpp-source-layout CS001, CS006). It uses account, conversation, delivery, pricing, content,
# media and what is below them; its targets link only what they name (no pp_base / pp_feature bundles).
pp_dude_module(messaging)
include(PpBrowserFeature)

# Built with the app only: its voice messages need media's devices; its stores are the app's, behind ports (CR024).
if(NOT PP_HEADLESS)
  pp_browser_add_lib_library(pp_messaging
    SOURCES
      AttachmentCache.cpp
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
      ConversationSummaryCodec.cpp
      GroupE2ePayloadCodec.cpp
      MentionAlert.cpp
      MessageRowSteps.cpp
      SentCopy.cpp
      EditMessage.cpp
      CopyAsk.cpp
      CardAsk.cpp
      CardAskGate.cpp
      PeerUpdateMarks.cpp
      TranscriptBodyCodec.cpp
      TranscriptAssembly.cpp
      TranscriptCipher.cpp
      SyncStateCodec.cpp
      ModelFacingJson.cpp
      PeerDisplayResolver.cpp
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
    pp_browser_add_lib_library(pp_messaging_testing
      SOURCES
        testing/InMemoryMessagingStores.cpp
      PUBLIC_LIBS
        pp_messaging
        pp_delivery_testing
        pp_conversation_testing)
  endif()
  pp_add_test_subdirectory(tests)

  # Voice messages (CR023 step 2): recording and playing a clip as Ogg Opus, the touch-and-hold gesture, and the
  # audio session they share with calls, on the media capability's device leases. Media is still the app's namespace
  # until it moves with the realtime plane (CR030), so this one target reads it through the app's bridge.
  pp_browser_add_lib_library(pp_messaging_voice
    SOURCES
      voice/AudioContainerSniff.cpp
      voice/AudioFilePlayer.cpp
      voice/OggOpus.cpp
      voice/VoiceAudioSession.cpp
      voice/VoiceDeviceBlock.cpp
      voice/VoiceFile.cpp
      voice/VoicePlayer.cpp
      voice/VoiceRecorder.cpp
    PUBLIC_LIBS
      pp_lib_media)
  pp_dude_module_reads_pbr(pp_messaging_voice)
  # Sound-file attachments (MP3 ...) play through the system's player: AVAudioPlayer on Apple, MediaPlayer on
  # Android; elsewhere they open in the system's app. Their card's title, artist and cover come from the system's tag
  # reader (AVAsset / MediaMetadataRetriever); elsewhere the card shows the name and a placeholder.
  if(APPLE)
    target_sources(pp_messaging_voice PRIVATE voice/AudioFilePlayer_Darwin.mm voice/AudioFileTags_Darwin.mm)
    target_link_libraries(pp_messaging_voice PRIVATE "-framework AVFoundation" "-framework CoreMedia"
                                                     "-framework Foundation")
  elseif(ANDROID)
    target_sources(pp_messaging_voice PRIVATE voice/AudioFilePlayer_Android.cpp voice/AudioFileTags_Android.cpp)
  else()
    target_sources(pp_messaging_voice PRIVATE voice/AudioFilePlayer_Default.cpp voice/AudioFileTags_Default.cpp)
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
    target_sources(pp_messaging_voice PRIVATE voice/VoiceSupport_Linux.cpp)
  else()
    target_sources(pp_messaging_voice PRIVATE voice/VoiceSupport_Default.cpp)
  endif()
  pp_add_test_subdirectory(voice/tests)

  # Chat attachments for any feature: the peer-direct blob request and its mesh transport (`/pp/blob/1.0.0`,
  # AmpChatBlobTransport), sending one (a direct push raced with the server upload, staging and resume:
  # AttachmentClient), fetching one (pending → peer → server: AttachmentFetch), background fetch + decrypt
  # (AttachmentFetchWorkflow), and the content store binding (AttachmentContent). Sealing, relay files, the
  # large-transfer lanes and the transfer metric are content's (capability-repos CR029).
  pp_browser_add_domain_library(pp_messaging_attachments
    SOURCES
      attachments/AmpChatBlobTransport.cpp
      attachments/AttachmentClient.cpp
      attachments/AttachmentContent.cpp
      attachments/AttachmentFetch.cpp
      attachments/AttachmentFetchWorkflow.cpp
      attachments/ChatBlobRequest.cpp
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

  # The conversations hub and what it runs: the inbox, routing, chat sync and history over the mesh, the delivery
  # orchestration, contact actions, the facade the app and its probes use, and the profile's data and runtimes.
  pp_browser_add_feature_library(pp_messaging_hub
    SOURCES
      hub/GroupMentions.cpp
      hub/ChatSyncWorkflow.cpp
      hub/ContactActionDispatcher.cpp
      hub/InboxController.cpp
      hub/MessageRouter.cpp
      hub/ConversationsHub.cpp
      hub/MessagingContactsPorts.cpp
      hub/ConversationsFacade.cpp
      hub/MessagingShellPorts.cpp
      hub/MessagingCompatPorts.cpp
      hub/MeshDeliveryOrchestrator.cpp
      hub/QueuedResend.cpp
      hub/PeerTransports.cpp
      hub/AmpChatHistoryTransport.cpp
      hub/ProfileData.cpp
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
