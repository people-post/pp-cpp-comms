#pragma once

#include "live/types/LivePairSessionTypes.h"

#include <cstdint>
#include "live/types/Names.h"

namespace pp::live {

struct LiveLinkId {
  uint64_t value = 0;
  explicit operator bool() const { return value != 0; }
};

/** Public leg view used by tests / callers (maps from bundle phase). */
enum class LiveLinkPhase {
  Closed = 0,
  ControlHello,
  AwaitingMedia,
  MediaReady,
};

/** A 1:1 call-media leg's session phase (LivePairLegs): its hello, its answer, its media (V033). */
enum class LiveBundlePhase {
  Idle = 0,
  OutboundHello,
  InboundHello,
  AwaitingMedia,
  MediaReady,
  Closing,
};

enum class LiveInboundHelloDecision {
  /** Adopt inbound; no outbound to abandon. */
  Accept = 0,
  /** Abandon outbound control, then adopt inbound (lost glare). */
  AcceptAndYield,
  /** Session busy — reject inbound. */
  RejectBusy,
  /** Local wins glare — reject inbound, keep outbound. */
  RejectGlare,
  /** The call's bundle belongs to another peer — reject inbound, keep the bundle. */
  RejectPeer,
};

struct LiveInboundHelloContext {
  LiveBundlePhase phase = LiveBundlePhase::Idle;
  bool has_outbound_control = false;
  bool offerer = false;
  /** Role-aware, antisymmetric winner (LocalWinsPairGlareForRoles). */
  bool local_wins_glare = true;
  /** Another call already bound/media-ready on this peer coordinator. */
  bool other_bundle_busy = false;
  /**
   * The call's bundle is bound to an authenticated PeerId other than the hello's. Anyone who learned
   * the call id can send one; a peer that lost glare must not take a stranger's hello as the answer.
   */
  bool from_another_peer = false;
};

LiveInboundHelloDecision DecideLiveInboundHello(const LiveInboundHelloContext& ctx);

enum class LiveHelloAckDecision {
  ProceedToMedia = 0,
  Fail,
  IgnoreStale,
  YieldOutbound,
};

struct LiveHelloAckContext {
  LiveBundlePhase phase = LiveBundlePhase::Idle;
  bool ack_ok = false;
  bool from_outbound_control = false;
  bool offerer = false;
  bool local_wins_glare = true;
  /** The refusal said "glare": the peer won the race, and its own hello is on its way. */
  bool refused_for_glare = false;
};

LiveHelloAckDecision DecideLiveHelloAck(const LiveHelloAckContext& ctx);

/** Map AMP bundle phase → libp2p session phase for transitional Phase() API. */
LivePairSessionPhase LiveBundlePhaseToSessionPhase(LiveBundlePhase phase);

LiveLinkPhase LiveBundlePhaseToLinkPhase(LiveBundlePhase phase);

bool LiveBundlePhaseIsActive(LiveBundlePhase phase);

// --- The leg's timers (the calls' policy; the paths' own are the mesh's, mesh/live/LivePathLogic.h) --------------
// Milliseconds on the legs' timer clock (LivePairLegs): monotonic in the product, a VirtualClock in tests.

/** A leg's connect (control hello → media ready) when its caller sets none; an inbound hello's leg too. */
inline constexpr int64_t kLiveConnectTimeoutMs = 15000;
/**
 * k4 (K008): a call without any path waits this long for a new one before it fails — each path set's reconnect window
 * (mesh::LivePathSetOptions::reconnect_window, the mesh's default the same).
 */
inline constexpr int64_t kLiveReconnectWindowMs = 30000;
/** k3 / k6: a move or a standby onto a link of a kind may take this long to reach the peer and open its channel. */
inline constexpr int64_t kLivePathMoveWithinMs = 5000;

} // namespace pp::live
