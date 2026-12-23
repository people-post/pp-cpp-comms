#pragma once

#include "live/types/ILiveTransport.h"
#include "live/types/LivePairSessionTypes.h"

#include "common/CodedFailure.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * Why a pair path reaches its peer (calls-through-live CT001): the product says which case, live builds the reach for it
 * from the pair's path policy (`ILivePolicy::PathPolicy`).
 */
enum class LivePairReachCase : uint8_t {
  /** The session's connect: the offerer reaches, the answerer awaits the offerer's link (`LivePairPath::Start`). */
  Connect,
  /** The answerer dials the offerer beside its wait, once it accepted (H013). */
  AnswererDial,
  /** A relayed standby beside the direct link the pair is on (K003): a circuit, never direct. */
  Standby,
  /** The pair lost its last path and reaches its peer again (k4, K014): the same policy as the connect. */
  Reanchor,
  /** Media leaves and never comes back (k3-4): a circuit under the running session, the offerer reaching. */
  TxOnlyEscalate,
};

/** The product's side of a reach: whom, in which role, and what the peer told it. */
struct LivePairIntent {
  /** The names the peer may be reached under: its mesh id first (the one dialled), then aliases. */
  std::vector<std::string> peer_keys;
  /** This side offered the session (Connect and TxOnlyEscalate: the offerer reaches, the answerer awaits). */
  bool offerer = false;
  /** The relays the peer said it holds reservations on, best first (H013, V070): a reach tries them first. */
  std::vector<std::string> advertised_relays;
  /** Connect, answerer: keep waiting for the offerer's link at least this long (H013); 0: the usual. */
  int64_t await_hold_ms = 0;
  /** Connect: this connect insists on a relayed link (the TX-only escalation's restart, once). */
  bool insist_relayed = false;
  /** Standby: the pair is on a punched link now (its standby asks at least Medium priority). */
  bool on_punched_link = false;
};

/** The link a reach settled on. */
struct LivePairLink {
  LiveLinkKind kind = LiveLinkKind::Unknown;
  /** A direct link that was hole-punched (`kind` is Direct). */
  bool punched = false;
};

/** A reach in flight (0: none). */
using LivePairReachId = uint64_t;

/** A reach's end: the link, or why the peer was not reached (the reach's failure wrapped, as a connect's). */
using LivePairReachRoe = CodedRoe<LivePairLink, LiveTransportErr>;
/**
 * Runs once per reach: on the reach's thread when it settles (the owner posts it home), or inline when it is cancelled
 * (`Aborted`).
 */
using LivePairReachDone = std::function<void(LivePairReachRoe)>;

const char* LivePairReachCaseName(LivePairReachCase reach_case);

} // namespace pp::live
