#pragma once

#include <algorithm>
#include <cstdint>

namespace pp::delivery {

/** The end of the year 9999 (Unix ms): no time a message or a relay states is taken for later. */
inline constexpr int64_t kLatestStatedMs = 253'402'300'799'999;

/**
 * A time somebody else states (Unix ms) as it is read: from 0 to kLatestStatedMs, so that what is counted with it stays
 * in range. One outside is held to the nearer end; where it is signed, the signature then does not verify.
 */
inline int64_t StatedMs(const int64_t stated) {
  return std::clamp<int64_t>(stated, 0, kLatestStatedMs);
}

} // namespace pp::delivery
