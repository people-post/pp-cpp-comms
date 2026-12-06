include(PpBrowserTesting)

# The legs on the mesh (transport/): the leg / compose tests drive real Amp stacks through the mesh's test harness.
file(GLOB _transport_tests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*_test.cpp")
add_executable(pp_live_transport_test
  ${_transport_tests})
target_link_libraries(pp_live_transport_test PRIVATE
  pp_live_transport
  pp_mesh
  pp_mesh_testing
  pp_core_people
  pp_crypto pp_core_base
  pp_core_net
  GTest::gtest
  GTest::gtest_main)
pp_browser_apply_warnings(pp_live_transport_test)
pp_browser_add_gtest(pp_live_transport_test)
