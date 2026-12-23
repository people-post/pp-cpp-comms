#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/**
 * A media relay's answer to a seat's quote, in live's words (calls-through-live CT002): the same fields the relay sends,
 * read from the mesh's quote where live attaches. Live reads its outcome, bandwidths and what the relay carries; the
 * price (`pricing_mode`, `rate`, the ceilings) only the product's gate reads (`ILivePolicy::QuoteGate`), so pricing can
 * change its form without touching live's logic.
 */
struct LiveRelayQuote {
  bool ok = false;
  /** Not ok: the relay's words, as one safe line. */
  std::string error;
  std::string quote_id;
  int64_t a_up_bps = 0;
  int64_t a_down_bps = 0;
  int64_t b_up_bps = 0;
  int64_t b_down_bps = 0;
  std::string pricing_mode = "volunteer";
  double rate = 0.0;
  int64_t ceiling_bytes = 0;
  double ceiling_amount = 0.0;
  /** The video levels the relay carries for this participant (ascending). */
  std::vector<uint8_t> video_levels;
  /** The relay carries this participant's data channels. */
  bool data = false;
  /** The relay tells this participant who publishes in its session. */
  bool publishers = false;
};

} // namespace pp::live
