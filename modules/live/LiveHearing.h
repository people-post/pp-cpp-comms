#pragma once

#include <cstdint>

namespace pp::live {

/**
 * What this device hears of a participant, for their tile (membership-convergence MC004 4): heard (or not heard yet),
 * reconnecting (nothing for the quiet window), or can't hear (nothing for the gone window, and still in the call: this
 * device's own word, never sent to anyone). The words are the product's.
 */
enum class LiveHearing : uint8_t { Heard, Reconnecting, CantHear };

inline const char* LiveHearingName(const LiveHearing hearing) {
  switch (hearing) {
    case LiveHearing::Heard:
      return "heard";
    case LiveHearing::Reconnecting:
      return "reconnecting";
    case LiveHearing::CantHear:
      return "cant_hear";
  }
  return "?";
}

} // namespace pp::live
