#pragma once

#include "live/LiveNetworkChange.h"
#include "live/LiveReachSignals.h"
#include "live/hub/ILivePolicy.h"
#include "live/types/LiveRelayQuote.h"
#include "mesh/host/LocalNetworkChange.h"
#include "mesh/l4/media_relay/MediaRelayTypes.h"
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

} // namespace pp::live
