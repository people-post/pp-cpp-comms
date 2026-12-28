# The media module: the devices, hardware codecs and media engine every realtime feature runs on — calls, broadcast,
# voice messages, the QR scanner ([L016]: no control thread waits on them). Below all of those; on pp-cpp-common, and on
# nothing of pp-cpp-core (pp-specs programs/dependency-graph DG013).
# Includes read "media/…", namespace pp::media (cpp-source-layout CS001, CS006).
pp_comms_module(media)

# Its types (headers only): what the engine reports and what it is told to send at, for the features that turn them
# into their own terms (calls: call quality, adaptation); the packet it sends and receives and the engine as a live
# session drives it (IMediaSessionEngine, live-sessions S3), which its lib adapts the engine to — so live's engine
# needs none of the GUI-only engine.
add_library(pp_media_types INTERFACE)
target_include_directories(pp_media_types INTERFACE ${PP_CAPABILITY_SRC})
target_link_libraries(pp_media_types INTERFACE pp_common)

# Devices (MediaDeviceArbiter and the SDL3 backend, the OS audio session), hardware codecs (GuardedVideoCodec over
# the platform's) and the media engine (MediaEngine: capture, encode, send / receive, decode, play), with its adapter to
# the session port in its types (MediaEngineAdapter, live-sessions S3). SDL3 devices and the platform codecs: GUI
# configures only.
if(NOT PP_HEADLESS)
  pp_comms_add_library(pp_media
    SOURCES
      AudioFocusInterruption.cpp
      AudioResetHandoff.cpp
      AudioSessionHolds.cpp
      AudioSessionInterruptions.cpp
      AndroidAudioSession.cpp
      AudioIo.cpp
      AudioOwner.cpp
      AudioOwnerTarget.cpp
      AudioSessionPlatform.cpp
      CameraModeChoice.h
      DecodeStallPolicy.h
      GuardedVideoCodec.cpp
      HearingMeter.cpp
      IosAudioSession.cpp
      MediaDeviceArbiter.cpp
      MediaEngine.cpp
      MediaEngineAdapter.cpp
      MediaHost.cpp
      MediaThreadStage.cpp
      MicEndpoints.cpp
      NoiseSuppressor.cpp
      PlatformLog.cpp
      ReconcileMismatch.cpp
      ResumeRetryChain.cpp
      SdlMediaDeviceBackend.cpp
      SdlWavFile.cpp
      SyntheticVideo.cpp
      ThreadCpu.cpp
      VideoArrivalStats.cpp
      VideoCodecFactory.cpp
      VideoCodecUnavailable.cpp
      VideoYuv.cpp
    PUBLIC_LIBS
      pp_media_types
      pp_mesh_types # the media channel byte (mesh/types/MediaChannel.h), a word media and calls share with the mesh
      Opus::opus
    PRIVATE_LIBS
      # Only media's device backend and platform files include SDL (pp-specs cpp-source-layout CS022): the modules
      # above reach the platform through media (PlatformLog, WavFile, AndroidPlatform).
      SDL3::SDL3)

  # Domain OS backends — source-select; do not compile MediaCodec TUs on Linux, etc.
  if(WIN32)
    target_sources(pp_media PRIVATE
      VideoCodec_Win32.cpp
      RemoteVideoLimit_Desktop.cpp
      CameraCandidates_Default.cpp
      DeviceVitals_Default.cpp
      ThreadCpu_Default.cpp
      MediaThreadName_Default.cpp
      AutoreleasePool_Default.cpp
      AudioSession_Default.cpp
      CameraCaptureOrientation_Default.cpp
      SdlAudioBootstrap_Default.cpp
      SdlAudioReset_Default.cpp
      MicPermission_Default.cpp
      CameraPermission_Default.cpp
      VoiceProcessingIo_Stub.cpp)
    target_link_libraries(pp_media PRIVATE mfplat mf mfuuid)
  elseif(APPLE)
    target_sources(pp_media PRIVATE VideoCodec_Darwin.cpp DeviceVitals_Darwin.mm MicPermission_Darwin.mm
      ThreadCpu_Darwin.mm MediaThreadName_Darwin.mm
      AutoreleasePool_Darwin.mm)
    target_link_libraries(pp_media PRIVATE
      "-framework Foundation"
      "-framework VideoToolbox"
      "-framework CoreMedia"
      "-framework CoreVideo"
      "-framework CoreFoundation")
    if(PP_IS_IOS)
      target_sources(pp_media PRIVATE
        AudioSession_Ios.mm
        CameraCandidates_Default.cpp
        CameraPermission_Ios.mm
        CameraCaptureOrientation_Ios.mm
        RemoteVideoLimit_Ios.cpp
        SdlAudioBootstrap_Ios.cpp
        SdlAudioReset_Default.cpp
        VoiceProcessingIo_Apple.cpp)
      target_link_libraries(pp_media PRIVATE "-framework AVFoundation" "-framework UIKit" "-framework AudioToolbox" "-framework CoreMotion")
    else()
      target_sources(pp_media PRIVATE
        AudioSession_Default.cpp
        CameraCandidates_Darwin.mm
        CameraCaptureOrientation_Default.cpp
        CameraPermission_Default.cpp
        RemoteVideoLimit_Desktop.cpp
        SdlAudioBootstrap_Default.cpp
        SdlAudioReset_Default.cpp
          VoiceProcessingIo_Apple.cpp)
      target_link_libraries(pp_media PRIVATE "-framework AudioToolbox" "-framework CoreAudio" "-framework AVFoundation")
    endif()
  elseif(ANDROID)
    target_sources(pp_media PRIVATE
      VideoCodec_Android.cpp
      RemoteVideoLimit_Android.cpp
      CameraCandidates_Default.cpp
      DeviceVitals_Android.cpp
      ThreadCpu_Default.cpp
      MediaThreadName_Default.cpp
      AutoreleasePool_Default.cpp
      AndroidPlatform_Android.cpp
      AudioSession_Android.cpp
      CameraCaptureOrientation_Android.cpp
      SdlAudioBootstrap_Default.cpp
      SdlAudioReset_Android.cpp
      MicPermission_Android.cpp
      CameraPermission_Android.cpp
      VoiceProcessingIo_Stub.cpp)
    target_link_libraries(pp_media PRIVATE mediandk camera2ndk)
  else()
    target_sources(pp_media PRIVATE
      VideoCodec_Linux.cpp
      RemoteVideoLimit_Desktop.cpp
      CameraCandidates_Default.cpp
      DeviceVitals_Default.cpp
      ThreadCpu_Default.cpp
      MediaThreadName_Default.cpp
      AutoreleasePool_Default.cpp
      AudioSession_Default.cpp
      CameraCaptureOrientation_Default.cpp
      SdlAudioBootstrap_Linux.cpp
      SdlAudioReset_Default.cpp
      MicPermission_Default.cpp
      CameraPermission_Default.cpp
      VoiceProcessingIo_Stub.cpp)
    # Linux VA-API (libva + DRM render node) — soft dep; stub builds without it.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(PP_LIBVA QUIET libva libva-drm)
    endif()
    if(PP_LIBVA_FOUND)
      target_compile_definitions(pp_media PRIVATE PP_HAS_LIBVA=1)
      target_include_directories(pp_media PRIVATE ${PP_LIBVA_INCLUDE_DIRS})
      target_link_libraries(pp_media PRIVATE ${PP_LIBVA_LIBRARIES})
      message(STATUS "pp-cpp-comms: Linux H264 — libva + libva-drm (VA-API)")
    else()
      message(WARNING
        "Linux H264 encode/decode needs libva development packages (best-effort VA-API).\n"
        "  Without them VideoCodec_Linux falls back to the unavailable stub (voice still works).\n"
        "  Debian/Ubuntu: sudo apt install libva-dev\n"
        "  Runtime also needs a VA driver (e.g. intel-media-va-driver / mesa-va-drivers).")
    endif()
  endif()

  option(PP_CALL_DENOISE "Run the capture-side noise suppressor in the media engine" ON)
  if(PP_CALL_DENOISE)
    target_compile_definitions(pp_media PRIVATE PP_CALL_DENOISE=1)
  endif()


  if(PP_BUILD_TESTS)
    # pp_media_testing (audio-resilience B3, B4, B2): audio devices for tests that work like real ones until a test
    # injects a fault (fail, hang until let go, silence, slow) at open, read, write or close; emulated phones that move
    # them; call rigs; the cross-call state ledger. Headless.
    pp_comms_add_library(pp_media_testing
      SOURCES
        testing/AudioCallRig.cpp
        testing/AudioIoRig.cpp
        testing/AudioSequence.cpp
        testing/CallMatrix.cpp
        testing/CrossCallLedger.cpp
        testing/EmulatedAndroidPhone.cpp
        testing/EmulatedIosPhone.cpp
        testing/FaultDeviceBackend.cpp
        testing/PhoneCallRig.cpp
        testing/StandstillWatch.cpp
      PUBLIC_LIBS
        pp_media
      PRIVATE_LIBS
        Opus::opus)
  endif()
  pp_add_test_subdirectory(tests)
endif()
