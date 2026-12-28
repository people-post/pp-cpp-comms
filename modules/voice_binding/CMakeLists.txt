# The voice_binding module: messaging's ports for a microphone and a speaker (IVoiceCaptureSource, IVoicePlaybackSink) on
# pp-cpp-media's devices, with the audio session and, on Android, the platform its sound files need (pp-specs
# programs/dependency-graph DG011). It knows both and holds no rule of a voice message. The app links it beside
# pp_messaging_voice; nothing in comms uses it. Includes read "voice_binding/…".
pp_comms_module(voice_binding)

if(NOT PP_HEADLESS)
  pp_comms_add_library(pp_voice_binding
    SOURCES
      ArbiterVoiceCaptureSource.cpp
      ArbiterVoicePlaybackSink.cpp
      VoiceAudioSession.cpp
      VoiceDeviceBlock.cpp
    PUBLIC_LIBS
      pp_media
      pp_messaging_voice)
  if(ANDROID)
    target_sources(pp_voice_binding PRIVATE AndroidVoice_Android.cpp)
  endif()
  pp_add_test_subdirectory(tests)
endif()
