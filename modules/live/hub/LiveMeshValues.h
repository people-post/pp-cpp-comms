#pragma once

#include "live/LiveNetworkChange.h"
#include "live/LivePairReach.h"
#include "live/LivePathPolicy.h"
#include "live/LiveReachSignals.h"
#include "live/hub/ILivePolicy.h"
#include "live/types/LiveRelayQuote.h"
#include "mesh/host/LocalNetworkChange.h"
#include "mesh/l4/media_relay/MediaRelayTypes.h"
#include "live/hub/LivePairReachDeps.h"
#include "live/types/LiveHealth.h"
#include "mesh/l4/media_relay/client/IMediaRelayClient.h"
#include "mesh/reach/PeerReachCoordinator.h"
#include "mesh/reach/SignalingPunchExchange.h"

#include "common/Error.h"

#include <functional>
#include "live/types/Names.h"

namespace pp::live {

/** The mesh's quote in live's words: every field as the relay sent it. */
LiveRelayQuote LiveRelayQuoteOf(const mesh::MediaRelayQuote& quote);

/** The product's gate (live's words) as the mesh's attach takes it; empty stays empty (the mesh accepts every quote). */
std::function<Roe<void>(const mesh::MediaRelayQuote&)> MeshQuoteGate(LiveQuoteGate gate);

/** The mesh's punch signal in live's words, and back: every field as it is. */
LivePunchSignal LivePunchSignalOf(const mesh::PunchSignal& signal);
mesh::PunchSignal MeshPunchSignal(const LivePunchSignal& signal);

/**
 * A network change as live's users read it: the attachment, and, with the mesh's change (null: none to give), whether
 * the attachment changed and whether the mesh decided to probe its links again (`moved`).
 */
LiveNetworkChange LiveNetworkChangeOf(const MobilityAttachment& attachment,
                                      const mesh::LocalNetworkChange* mesh_change);

/** A relay session's health as the mesh's client reports it. */
LiveRelayHealth LiveRelayHealthOf(const mesh::MediaRelayClientHealth& relay);

/** The coordinator's ports for a pair's reach. */
mesh::PeerReachPorts MeshReachPorts(const LivePairReachDeps& deps);

/**
 * The mesh's reach request for a pair's `reach_case` (calls-through-live CT001): whom and in which role from `intent`,
 * the rest from the pair's path `policy` —
 *
 * - **Connect:** the offerer reaches, the answerer awaits (holding `await_hold_ms`); the policy's relay-only, punch and
 *   race; the advertised relays when reaching; relayed only when the intent insists.
 * - **AnswererDial, Reanchor:** reach, with the connect's policy and the advertised relays.
 * - **Standby:** reach a circuit only, at the policy's standby priority for the pair's link (punched: Medium at least).
 * - **TxOnlyEscalate:** a circuit only; the offerer reaches, the answerer awaits.
 */
mesh::PeerReachRequest MeshReachRequest(LivePairReachCase reach_case, const LivePairIntent& intent,
                                        const LivePathPolicy& policy);

/** The link the mesh's reach settled on, in live's words. */
LivePairLink LivePairLinkOf(mesh::PeerLinkKind kind);

} // namespace pp::live
