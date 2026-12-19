# Media's own tests: the engine, devices and codecs on SDL3's dummy drivers and the platform's codecs.
set(_pp_media_extra_tests "")
if(APPLE)
  list(APPEND _pp_media_extra_tests ${CMAKE_CURRENT_SOURCE_DIR}/autorelease_pool_darwin_test.mm)
endif()

if(ANDROID OR (APPLE AND PP_IS_IOS))
  set(_pp_expected_remote_video_limit 4)
else()
  set(_pp_expected_remote_video_limit 8)
endif()

pp_comms_add_folder_tests(
  pp_media
  pp_media_test
  EXTRA_SOURCES ${_pp_media_extra_tests}
  PRIVATE_DEFINITIONS PP_EXPECTED_REMOTE_VIDEO_LIMIT=${_pp_expected_remote_video_limit}
  # The audio matrix's full product (audio-resilience ar2): run by `ctest -L matrix-full`, left out of CI. The long
  # run of seeded sequences (ar4): `ctest -L ar4-random`, left out of CI too.
  LABELLED_FILTER "IosFull/*:AndroidFull/*:FaultsFull/*" "AudioSequenceRandom.*"
  LABEL matrix-full ar4-random
  LINK_LIBS pp_media_testing "$<$<PLATFORM_ID:Darwin>:-framework Foundation>")
