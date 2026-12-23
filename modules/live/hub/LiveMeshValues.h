#pragma once

#include "live/hub/ILivePolicy.h"
#include "live/types/LiveRelayQuote.h"
#include "mesh/l4/media_relay/MediaRelayTypes.h"

#include "common/Error.h"

#include <functional>
#include "live/types/Names.h"

namespace pp::live {

/** The mesh's quote in live's words: every field as the relay sent it. */
LiveRelayQuote LiveRelayQuoteOf(const mesh::MediaRelayQuote& quote);

/** The product's gate (live's words) as the mesh's attach takes it; empty stays empty (the mesh accepts every quote). */
std::function<Roe<void>(const mesh::MediaRelayQuote&)> MeshQuoteGate(LiveQuoteGate gate);

} // namespace pp::live
