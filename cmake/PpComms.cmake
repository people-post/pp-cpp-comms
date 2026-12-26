# pp-cpp-comms: the comms modules — the records plane (content, delivery, pricing, conversation, account, messaging) and
# the realtime plane (media, live, calls) — on pp-cpp-core, peer_rpc (a protocol on a node's port, one request and one
# answer), net_binding, the records' ports bound to Amp and the mesh, and calls_binding, calls' ports bound to the records.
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
set(PP_CAPABILITY_BELOW_calls_binding base people payment net content delivery pricing conversation media live calls)
# The order their targets need the ones below them defined first.
set(PP_COMMS_MODULES content delivery peer_rpc pricing conversation account media live messaging net_binding calls calls_binding)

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
      _pp_comms_check_link_names("${PP_COMMS_ROOT}/modules/${_pp_m}" ${_pp_m})
    endif()
  endforeach()
endfunction()

# A module's floor is what its files need (projects/records-off-network R3). Every pp_* name a target of the module links
# must be a target when the module is added: a module is added after those below it, so a name from a module that is
# not below it is no target in a build of the module alone (scripts/check/check_module_floors.sh configures each so),
# and fails here instead of reaching a consumer's linker as -l<name>.
function(_pp_comms_check_link_names dir module)
  get_property(_pp_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
  foreach(_pp_t IN LISTS _pp_targets)
    set(_pp_libs "")
    foreach(_pp_prop LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
      get_target_property(_pp_l ${_pp_t} ${_pp_prop})
      if(_pp_l)
        list(APPEND _pp_libs ${_pp_l})
      endif()
    endforeach()
    foreach(_pp_item IN LISTS _pp_libs)
      # A name alone, or inside a generator expression ($<LINK_ONLY:pp_x>, $<$<...>:pp_x,pp_y>).
      string(REGEX MATCHALL "(^|[:,])pp_[A-Za-z0-9_]+" _pp_names "${_pp_item}")
      foreach(_pp_n IN LISTS _pp_names)
        string(REGEX REPLACE "^[:,]" "" _pp_n "${_pp_n}")
        if(NOT TARGET ${_pp_n})
          message(FATAL_ERROR "${module}: ${_pp_t} links ${_pp_n}, which is no target here: a module links only what is "
                              "below it (cmake/PpComms.cmake, PP_CAPABILITY_BELOW_${module})")
        endif()
      endforeach()
    endforeach()
  endforeach()
  get_property(_pp_subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
  foreach(_pp_d IN LISTS _pp_subdirs)
    _pp_comms_check_link_names("${_pp_d}" ${module})
  endforeach()
endfunction()
