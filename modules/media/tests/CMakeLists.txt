# Media's own tests: the engine, devices and codecs on SDL3's dummy drivers and the platform's codecs.
set(_pp_media_extra_tests "")
if(APPLE)
  list(APPEND _pp_media_extra_tests ${CMAKE_CURRENT_SOURCE_DIR}/autorelease_pool_darwin_test.mm)
endif()

pp_comms_add_folder_tests(
  pp_media
  pp_media_test
  EXTRA_SOURCES ${_pp_media_extra_tests}
  LINK_LIBS pp_media_testing "$<$<PLATFORM_ID:Darwin>:-framework Foundation>")
