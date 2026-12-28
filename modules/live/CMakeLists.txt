# The live module: the live plane's media session that calls and broadcast share, above pp-cpp-media's types and below both products
# (it never uses the conversation). One shared vocabulary and seat, each product's workflow on top (media-client-layers
# L001, L002: mechanism only, no base class). Includes read "live/…", namespace pp::live (cpp-source-layout CS001,
# CS006). Its targets link only what they name. All of it builds headless too (LS005): it needs only the base, media's
# types, the mesh and Amp.
pp_comms_module(live)

# Its types: the media leg's health and wire names, the relay stream id, the media sessions' owner, live's clock —
# shared by calls, broadcast and the app.
add_library(pp_live_types STATIC
  types/LiveClock.cpp
  types/LiveHealth.cpp)
target_include_directories(pp_live_types PUBLIC ${PP_CAPABILITY_SRC})
target_link_libraries(pp_live_types PUBLIC pp_core_base pp_media_types)
pp_comms_apply_warnings(pp_live_types)

# The live session's pure logic: a media key wrapped for one peer (MediaKeyWrap); the direct media leg's vocabulary
# (LivePairSessionTypes), its session's decisions (LivePairSessionLogic, LiveBundleLogic) and messages
# (LiveControlCodec), which transport/ runs; the media seat (LiveMediaClaim), mobility and the path policy
# (LiveMobility, LivePathPolicy, LivePathMobility), adaptation (LiveAdaptation), the direct and hop planners' decisions
# (LiveSessionPath: the session's path; LivePairPathLogic, LivePlannerSelectLogic, LiveTxOnlyEscalation,
# SeedParkOutcome), why and whom a pair path reaches (LivePairReach), the hop's epoch key ring (LiveKeyRing), the session's roles (LiveRole), the participants'
# liveness clocks and a frame's freshness (ParticipantLiveness, V067; the windows stay the product's), and the data
# track's numbering, resends and gaps (LiveDataTrack, traffic-classes TC009), and what names and proves a relay seat
# (RelaySeatKeys, MEDIA_FRAMES § Seats and keys).
pp_comms_add_library(pp_live
  SOURCES
    LiveAdaptation.cpp
    LiveBundleLogic.cpp
    LiveControlCodec.cpp
    LiveDataTrack.cpp
    LiveErrorCode.cpp
    LiveKeyRing.cpp
    LiveMediaClaim.cpp
    LiveMobility.cpp
    LivePairPathLogic.cpp
    LivePairReach.cpp
    LiveSessionPath.cpp
    LivePairSessionLogic.cpp
    LivePathMobility.cpp
    LivePathPolicy.cpp
    LiveRole.cpp
    LiveSignal.cpp
    LiveSignalCodec.cpp
    MediaKeyWrap.cpp
    ParticipantLiveness.cpp
    RelaySeatKeys.cpp
  PUBLIC_LIBS
    pp_live_types
    pp_core_error
    pp_core_crypto
    sodium)
pp_add_test_subdirectory(tests)

# The media legs on the mesh (transport/): the 1:1 call's session on the live paths (LivePairLegs: hello, glare,
# busy, bye, frame crypto), the paths themselves (LivePaths: migration, failover, liveness; docs/LIVE_PATHS.md), the
# transport behind ILiveTransport (LivePathsTransport), the punch exchange over a session's signalling
# (SignalingPunchExchange), and a live seat's attach (MediaRelayAttach) with its request (LiveRelayAttach), which calls'
# hop path and a consumer's workflows build theirs with. A client of the mesh, not part of it.
pp_comms_add_library(pp_live_transport
  SOURCES
    transport/LivePairLegs.cpp
    transport/LivePathLogic.cpp
    transport/LivePathMessages.cpp
    transport/LivePathPort.cpp
    transport/LivePaths.cpp
    transport/LivePathsTransport.cpp
    transport/LiveRelayAttach.cpp
    transport/MediaRelayAttach.cpp
    transport/SignalingPunchExchange.cpp
  PUBLIC_LIBS
    pp_live_types
    pp_live
    pp_mesh_connectivity
    pp_mesh_media_relay
    pp_mesh_shared
    pp_core_crypto
    pp_amp_link)
pp_add_test_subdirectory(transport/tests)

# The live-session engine calls and broadcast compose (hub/; live-sessions S3, LS001). Every part of it is passive
# (LS006): no posts, timers or waits; the products' runners host the sessions they create
# (scripts/check/check_owner_runners.sh holds it so).
#
# The session (LiveSession: the engine's start and stop, its one key ring, its participants — LiveParticipant, each
# with its stream id and V067 clock — and their liveness watch, its events' outbox) and its handle on the media engine
# (LiveEngineHandle), over media's session port (IMediaSessionEngine), never the GUI-only engine; a relay seat's data
# plane (LiveFrameChannel) on published views (LivePathView) and closable send ports (LiveSendPort); the data track as
# its paths share it (LiveDataPlane, traffic-classes TC009); its seat on a media
# relay (LiveRelaySeat); its two paths (LS003 3): the pair path (LivePairPath: the connect sequence, its Diag lines in
# LiveConnectDiag, the receive side, the recovery) and the relay path (LiveRelayPath: the seat taken and
# kept, its streams, the liveness step, the recovery); the policy and signals ports (ILivePolicy, ILiveSignals); the
# reach signals a product carries for the pair (LiveReachSignaling: the signalled punch, the relay hint); the hop service
# (LiveHopService: the relay hops a session may use, their caps, ranking and planning — LiveRelayCaps, LiveHopRanking,
# LiveHopPlanning, LiveHopPlan; what a relay scores, LiveMediaHopRank); this device's side (LiveDevice, LiveDoorway).
pp_comms_add_library(pp_live_hub
  SOURCES
    hub/LiveConnectDiag.cpp
    hub/LiveDataPlane.cpp
    hub/LiveDevice.cpp
    hub/LiveDoorway.cpp
    hub/LiveEngineHandle.cpp
    hub/LiveFrameChannel.cpp
    hub/LiveHopPick.cpp
    hub/LiveHopPlan.cpp
    hub/LiveHopPlanning.cpp
    hub/LiveHopRanking.cpp
    hub/LiveHopService.cpp
    hub/LiveHost.cpp
    hub/LiveInBand.cpp
    hub/LiveLivenessStep.cpp
    hub/LiveMediaHopRank.cpp
    hub/LiveMeshNetwork.cpp
    hub/LiveMeshValues.cpp
    hub/LiveNoMediaEngine.cpp
    hub/LivePairPath.cpp
    hub/LivePairPathRecovery.cpp
    hub/LivePeerProbe.cpp
    hub/LiveParticipant.cpp
    hub/LiveReachSignaling.cpp
    hub/LiveRelayCaps.cpp
    hub/LiveRelayPath.cpp
    hub/LiveRelayPathRecovery.cpp
    hub/LiveRelayPathSeat.cpp
    hub/LiveRelaySeat.cpp
    hub/LiveSendPort.cpp
    hub/LiveSenderInstance.cpp
    hub/LiveSession.cpp
  PUBLIC_LIBS
    pp_live_types
    pp_live
    pp_live_transport
    pp_media_types
    pp_mesh_connectivity
    pp_mesh_reach
    pp_core_people)

if(PP_BUILD_TESTS)
  # pp_live_testing (live-sessions S2, LS004): the deterministic fake-network simulator live's, calls' and broadcast's
  # tests run the paths on — a manual clock and queue (LiveSim), links with delay, loss, reorder and roaming (SimNet), a
  # media relay and its client (SimRelay), the pair transport with the mesh's dial and circuit reach and NAT kinds
  # (SimPair), the engine port's 40 ms sender (SimEngine), the golden traces (SimGolden); and the hub's fakes. Test
  # binaries only; headless.
  pp_comms_add_library(pp_live_testing
    SOURCES
      testing/LiveSim.cpp
      testing/SealedFrames.cpp
      testing/SimEngine.cpp
      testing/SimGolden.cpp
      testing/SimNet.cpp
      testing/SimPair.cpp
      testing/SimRelay.cpp
      testing/SimTrace.cpp
    PUBLIC_LIBS
      pp_live_transport)
  pp_add_test_subdirectory(hub/tests)
endif()
