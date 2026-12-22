# pp-cpp-comms: the comms modules — the records plane (content, delivery, pricing, conversation, account, messaging) and
# the realtime plane (media, live, calls) — on pp-cpp-core, peer_rpc (a protocol on a node's port, one request and one
# answer), and net_binding, the records' ports bound to Amp and the mesh.
#
# An app adds this repo's cmake/ to its module path after pp-cpp-core's, includes this file, and calls
# pp_comms_add_modules(<names>): each named module with the modules below it, in their order. This repo's own root
# does the same for its CI.
include_guard(GLOBAL)
get_filename_component(PP_COMMS_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# What each module builds on, pp-cpp-core's capabilities included (core's net builds on its payment, so a module on net
# has payment too); scripts/check/check_module_edges.py holds the includes to it.
set(PP_CAPABILITY_BELOW_content base people payment net)
set(PP_CAPABILITY_BELOW_delivery base people payment net content)
set(PP_CAPABILITY_BELOW_peer_rpc base people payment net content delivery)
set(PP_CAPABILITY_BELOW_pricing base people payment net content delivery)
set(PP_CAPABILITY_BELOW_account base people payment net content delivery)
set(PP_CAPABILITY_BELOW_conversation base people payment net content delivery pricing)
set(PP_CAPABILITY_BELOW_media base)
set(PP_CAPABILITY_BELOW_live base people payment net media)
set(PP_CAPABILITY_BELOW_messaging base people payment net content delivery pricing conversation account media)
set(PP_CAPABILITY_BELOW_calls base people payment net content delivery pricing conversation media live)
set(PP_CAPABILITY_BELOW_net_binding base people payment net content delivery peer_rpc pricing conversation account media
    messaging)
# The order their targets need the ones below them defined first.
set(PP_COMMS_MODULES content delivery peer_rpc pricing conversation account media live messaging net_binding calls)

include(PpCommsModule)

# The named modules and those below them, each added once.
function(pp_comms_add_modules)
  set(_pp_want "")
  foreach(_pp_m IN LISTS ARGN)
    if(NOT _pp_m IN_LIST PP_COMMS_MODULES)
      message(FATAL_ERROR "pp_comms_add_modules: no module '${_pp_m}' (modules: ${PP_COMMS_MODULES})")
    endif()
    list(APPEND _pp_want ${_pp_m} ${PP_CAPABILITY_BELOW_${_pp_m}})
  endforeach()
  # Opus and SDL3 are for media's engine and devices (pp_media), and voice messages: a GUI build's. A headless one
  # (live alone) builds on media's types only, and adds neither.
  if("media" IN_LIST _pp_want AND NOT PP_HEADLESS)
    include(PpCommsDependencies) # Opus
    include(PpCommsSdl) # SDL3 for media's devices
  endif()
  get_property(_pp_added GLOBAL PROPERTY PP_COMMS_ADDED)
  foreach(_pp_m IN LISTS PP_COMMS_MODULES)
    if(_pp_m IN_LIST _pp_want AND NOT _pp_m IN_LIST _pp_added)
      add_subdirectory("${PP_COMMS_ROOT}/modules/${_pp_m}" "${CMAKE_CURRENT_BINARY_DIR}/comms/${_pp_m}")
      set_property(GLOBAL APPEND PROPERTY PP_COMMS_ADDED ${_pp_m})
    endif()
  endforeach()
endfunction()
