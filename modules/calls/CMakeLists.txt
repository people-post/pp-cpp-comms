# The calls module (projects/capability-repos CR003, CR020, CR022, CR030): 1:1 and group audio / video calls — the call
# vocabulary and stores, the call sounds (audio/) and the session orchestration (hub/), on the media module's engine and
# devices and the live session it shares with broadcast (modules/live: the media legs on the mesh are live's). Delivery
# carries its signaling; it never uses messaging. Includes read "calls/…", namespace pp::calls (cpp-source-layout
# CS001, CS006). Its targets link only what they name. Nothing of it builds headless (pp-node needs none of it;
# pp-call-probe is never headless).
pp_dude_module(calls)
include(PpBrowserFeature)

if(NOT PP_HEADLESS)
  # Call vocabulary, control codec, session and media-key stores, and the call's pure hop / migration logic (the seat,
  # path policy and planners' decisions are live's). Messaging carries call control without knowing it
  # (docs/architecture/CALLS.md).
  pp_browser_add_lib_library(pp_calls
    SOURCES
      CallControlCodec.cpp
      CallControlGate.cpp
      CallControlFamily.cpp
      CallGuests.cpp
      CallHopAttachLogic.cpp
      CallHopJoinLogic.cpp
      CallHopPlan.cpp
      types/CallLifecycleTypes.cpp
      CallLiveSignalWire.cpp
      CallMediaErrorText.cpp
      CallMediaKeyExchange.cpp
      types/ICallMediaKeyStore.cpp
      CallScreen.cpp
      CallSessionLogic.cpp
      CallSessionQueries.cpp
      CallSummaryLogic.cpp
      CallTypes.cpp
      LiveCall.cpp
      PeerCapsLogic.cpp
      SoftMigrateLogic.cpp
    PUBLIC_LIBS
      pp_live_types
      pp_live
      pp_media_types
      pp_delivery_types
      pp_conversation_types
      pp_pricing
      pp_core_error
      pp_core_crypto
      sodium)

  if(PP_BUILD_TESTS)
    # Calls' stores in memory (sessions, media keys): test binaries only, never linked into the app.
    pp_browser_add_lib_library(pp_calls_testing
      SOURCES
        testing/InMemoryCallStores.cpp
      PUBLIC_LIBS
        pp_calls)
  endif()
  pp_add_test_subdirectory(tests)

  # The call's sounds: the incoming ringtone and the caller's ringback, on media's speaker lease and audio session (a
  # ringback holds the session while it plays: AudioSession tone holds).
  pp_browser_add_lib_library(pp_calls_audio
    SOURCES
      audio/CallRingtone.cpp
      audio/Ringback.cpp
    PUBLIC_LIBS
      pp_media)
  pp_add_test_subdirectory(audio/tests)

  # Call session orchestration (F004 / F007). Delivery via CallDeliveryPorts; the conversations hub binds
  # CallControlInboundPorts — no MeshDeliveryOrchestrator include.
  pp_browser_add_feature_library(pp_calls_hub
    SOURCES
      hub/CallDirectPath.cpp
      hub/CallHopService.cpp
      hub/CallMediaPlane.cpp
      hub/CallSessionWorkflow.cpp
      hub/CallDevice.cpp
      hub/CallSessionManager.cpp
      hub/CallReads.cpp
      hub/CallStack.cpp
      hub/LocalNetworkReaction.cpp
      hub/CallsLoop.cpp
      hub/CallHopPath.cpp
      hub/CallUiBackend.cpp
      hub/LiveCallMedia.cpp
      hub/CallMedia.cpp
      hub/CallControlClient.cpp
      hub/CallInitiationBilling.cpp
      hub/CallReachSignals.cpp
      hub/CallHopRanking.cpp
      hub/CallHopPlanning.cpp
      hub/CallLivePolicy.cpp
      hub/CallLiveSignals.cpp
    PUBLIC_LIBS
      pp_core_crypto
      pp_media
      pp_delivery
      pp_pricing
      pp_calls
      pp_amp_link
      pp_mesh
      pp_live_transport
      pp_live_hub
      pp_core_people
      pp_core_runtime
      pp_core_runtime_app)
  pp_add_test_subdirectory(hub/tests)
endif()
