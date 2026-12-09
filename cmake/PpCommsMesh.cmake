# What this repo's own build adds for the modules it builds, once pp-cpp-core's cmake/PpCapabilitiesRoot.cmake knows
# which (PP_CAPABILITIES_BUILT; the root names this file in PP_CAPABILITIES_APP_MODULES): pp-cpp-amp and pp-cpp-mesh for
# the modules on the mesh — delivery, live, messaging, calls. pp-cpp-core added both until v3.0.0; since then the build
# that needs them does (pp-dude capability-repos CR031 step 8). Core's root has added pp-cpp-common, pp-cpp-crypto and
# pp-cpp-mesh-types by then.
#
# cmake/PpCppAmp.cmake and cmake/PpCppMesh.cmake are pp-node's files, byte for byte, so an app whose module path holds
# both repos' cmake/ (pp-dude) loads the same either way; scripts/check/check_node_cmake_copies.sh keeps them so.
include_guard(GLOBAL)

set(_pp_comms_on_the_mesh FALSE)
foreach(_pp_m delivery live messaging calls)
  if(_pp_m IN_LIST PP_CAPABILITIES_BUILT)
    set(_pp_comms_on_the_mesh TRUE)
  endif()
endforeach()
if(_pp_comms_on_the_mesh)
  include(PpCppAmp)
  include(PpCppMesh)
endif()
