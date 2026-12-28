# The calls module: 1:1 and group audio / video calls — the call vocabulary and stores, the call sounds (audio/) and the
# session orchestration (hub/), on pp-cpp-media's engine and devices and the live session it shares with broadcast
# (modules/live: the media legs on the mesh are live's).
# Includes read "calls/…", namespace pp::calls (cpp-source-layout CS001, CS006). Its targets link only what they name.
# It includes and links nothing of chats, groups or message delivery: what it needs of them it asks through ports of its
# own (pp-specs programs/dependency-graph DG011), which whoever composes the stack answers. Nothing of it builds headless
# (a serving node needs none of it; a call probe is never headless).
pp_comms_module(calls)

if(NOT PP_HEADLESS)
  # Call vocabulary, control codec, session and media-key stores, and the call's pure hop / migration logic (the seat,
  # path policy and planners' decisions are live's). What carries its control knows nothing of it
  # (docs/architecture/CALLS.md).
  pp_comms_add_library(pp_calls
    SOURCES
      CallControlCodec.cpp
      CallControlGate.cpp
      CallGuests.cpp
      CallRemovedSet.cpp
      CallHopAttachLogic.cpp
      CallGroupRelay.cpp
      CallHopJoinLogic.cpp
      types/CallLifecycleTypes.cpp
      CallLiveSignalWire.cpp
      CallMediaErrorText.cpp
      CallKeyAuthority.cpp
      CallMediaKeyExchange.cpp
      types/ICallMediaKeyStore.cpp
      CallScreen.cpp
      CallSessionLogic.cpp
      CallSessionQueries.cpp
      CallSummaryLogic.cpp
      CallSummaryRow.cpp
      CallTypes.cpp
      LiveCall.cpp
      SoftMigrateLogic.cpp
    PUBLIC_LIBS
      pp_live_types
      pp_live
      pp_media_types
      pp_core_payment
      pp_core_error
      pp_core_crypto
      sodium)

  if(PP_BUILD_TESTS)
    # Calls' stores in memory (sessions, media keys): test binaries only, never linked into the app.
    pp_comms_add_library(pp_calls_testing
      SOURCES
        testing/InMemoryCallStores.cpp
      PUBLIC_LIBS
        pp_calls)
  endif()
  pp_add_test_subdirectory(tests)

  # The call's sounds: the incoming ringtone and the caller's ringback, on media's speaker lease and audio session (a
  # ringback holds the session while it plays: AudioSession tone holds).
  pp_comms_add_library(pp_calls_audio
    SOURCES
      audio/CallRingtone.cpp
      audio/Ringback.cpp
    PUBLIC_LIBS
      pp_media)
  pp_add_test_subdirectory(audio/tests)

  # Call session orchestration. What it sends goes out through CallDeliveryPorts and ICallLines, what comes comes through
  # CallInboundPort.
  pp_comms_add_library(pp_calls_hub
    SOURCES
      hub/CallDirectPath.cpp
      hub/CallSessionWorkflow.cpp
      hub/CallDevice.cpp
      hub/CallSessionManager.cpp
      hub/CallReads.cpp
      hub/CallStack.cpp
      hub/CallsLoop.cpp
      hub/CallHopPath.cpp
      hub/CallUiBackend.cpp
      hub/LiveCallMedia.cpp
      hub/CallMedia.cpp
      hub/CallControlClient.cpp
      hub/CallInitiationBilling.cpp
      hub/CallReachSignals.cpp
      hub/CallLivePolicy.cpp
      hub/CallLiveSignals.cpp
    PUBLIC_LIBS
      pp_core_crypto
      pp_media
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
