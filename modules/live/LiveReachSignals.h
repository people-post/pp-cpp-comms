#pragma once

#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The signals a live session's path sends its peer over the product's own signalling, in live's words
 * (calls-through-live CT004): live makes and reads them; the product carries them, encoded as its signalling does
 * today, and reads nothing in them.
 */

/** One side's punch candidates when a punch is exchanged over the signalling (H012): an offer or an answer. */
struct LivePunchSignal {
  std::string epoch_id;
  int window_ms = 0;
  std::vector<std::string> addrs;
  /** The sender's PeerId (offer: the one that asks; answer: the one asked). */
  std::string peer_id;
};

/** The rendezvous relay our reach chose, told to the peer so its late reserve can prefer it (H011). */
struct LiveRelayHint {
  std::string relay;
};

/** What a peer said of itself in the product's signalling that live's paths use. */
struct LivePeerCaps {
  /** It serves as a media relay (V030). */
  bool media_relay = false;
};

} // namespace pp::live
