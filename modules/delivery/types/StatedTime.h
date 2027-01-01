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

/** How far ahead of our clock a time somebody else states may be taken (pp-specs programs/outside-time, rule 2). */
inline constexpr int64_t kStatedSkewMs = 5LL * 60 * 1000;

/**
 * Until when something given to us holds, taken at `now_ms`: the end its giver stated, and no further ahead of our
 * clock than the longest such a thing lives, and the skew (pp-specs programs/outside-time, rule 2b).
 */
inline int64_t HeldEndMs(const int64_t stated_end_ms, const int64_t now_ms, const int64_t longest_life_ms) {
  return std::min(stated_end_ms, now_ms + longest_life_ms + kStatedSkewMs);
}

} // namespace pp::delivery
