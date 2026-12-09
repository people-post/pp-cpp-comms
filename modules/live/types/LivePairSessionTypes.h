#pragma once

#include "core/crypto/CryptoTypes.h"

#include <cstdint>
#include <string>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The vocabulary of a call's 1:1 media session (V033): its phases and events, the kind of link it
 * rides and what a connect names. The transport (domain/transport) runs it; the pure decisions
 * over it (LivePairSessionLogic, LiveBundleLogic) live beside it.
 */

/** Transport session phases for 1:1 call-media (V033). Product UX phases are the calls' projection (LiveCall::Phase). */
enum class LivePairSessionPhase {
  Idle = 0,
  Dialing,
  HelloOutbound,
  HelloInbound,
  Adopting,
  MediaReady,
  Detaching,
};

enum class LivePairSessionEvent {
  ConnectRequested = 0,
  OpenStreamOk,
  OpenStreamFail,
  InboundStream,
  HelloOk,
  HelloFail,
  AdoptWon,
  AdoptLost,
  DuplexStarted,
  DuplexEof,
  DuplexError,
  DetachRequested,
  ConnectTimeout,
  HandlerCleared,
  ConnectSuperseded,
};

struct LivePairConnectParams {
  std::string peer_key;
  std::string session_id;
  uint32_t media_epoch = 1;
  ByteVector media_key;
  /**
   * The product's seal context for the pair's frames (pp-cpp-mesh MediaFrame, A029 H2; calls: CallMediaPairContext):
   * the bundle seals and opens under it and never spells one itself (LS003). Empty: nothing opens.
   */
  std::string frame_context;
  bool offerer = true;
  /**
   * This end's pair policy is relay only (projects/privacy T1, LivePathPolicy::relay_only): every path the leg's set
   * takes is relayed — its open, moves, standbys, quiet rebinds, no automatic upgrade, a peer's move onto a direct link
   * refused (the mesh's live paths hold it; pp-dude capability-repos CR031 step 8, NETWORK_LAYERS § Decided at step 8,
   * point 3). An outbound leg's connect params say it; an inbound leg's answer does (LiveInboundPorts::relay_only),
   * whatever reach the peer dialed with.
   */
  bool relay_only = false;
};

/** Kind of mesh link the active call-media channels are bound on (path label truth). */
enum class LiveLinkKind {
  Unknown,
  /** ADP association (dialed or punched). */
  Direct,
  /** Nested link over a relay circuit carrier. */
  Relayed,
};

} // namespace pp::live
