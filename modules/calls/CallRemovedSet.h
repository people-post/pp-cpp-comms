#pragma once

#include "calls/CallTypes.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace pp::calls {

/**
 * MC007: one call's removed set. Per identity a counter: odd while removed, even once readmitted, 0 never removed.
 * Merging keeps the larger, so order and repeats do not matter and absence lifts nothing. A removal moves an even
 * number to the next odd one, a lift an odd one to the next even; either on the other state changes nothing. At most
 * kMaxIdentities: a new identity, when full, takes the place of one that is no guest here, or is refused. Pure.
 */
class CallRemovedSet {
public:
  static constexpr size_t kMaxIdentities = 32;
  /**
   * The largest count taken in, odd: at the bound the identity stays removed. A count above it is ignored, so nothing a
   * peer sends can make the next removal or lift wrap around; an honest call never comes near it.
   */
  static constexpr uint32_t kMaxCount = (uint32_t{1} << 20) + 1;

  /**
   * Whether `identity` has a row labelled a guest here: a full set keeps those, and gives way for anyone else first (a
   * held entry naming a member, or someone with no row, cannot block a guest's removal).
   */
  using IsGuestHere = std::function<bool(const std::string& identity)>;

  enum class Taken : uint8_t {
    /** The count moved up. */
    Changed,
    /** Nothing new: the same or an older count. */
    Same,
    /** A new identity with no room for it (full of guests' removals): ignored. */
    Full,
  };

  /** `identity`'s count (0: never removed). */
  uint32_t Count(const std::string& identity) const;
  bool IsRemoved(const std::string& identity) const { return Count(identity) % 2 == 1; }

  /** The number a removal of `identity` gives: the current one when already removed, the next odd one otherwise. */
  uint32_t NextRemoval(const std::string& identity) const;
  /**
   * The number a lift of `identity` gives: the next even one when removed (above kMaxCount at the bound, so Merge
   * ignores it and they stay removed), the current one otherwise.
   */
  uint32_t NextLift(const std::string& identity) const;

  /** Take `count` in: the larger of it and what is held. A count of 0 or above kMaxCount changes nothing. */
  Taken Merge(const CallRemovalCount& count, const IsGuestHere& is_guest_here);

  /** The whole set, for the wire (`removals`). */
  CallRemovals Snapshot() const;
  bool empty() const { return counts_.empty(); }

private:
  std::map<std::string, uint32_t> counts_;
};

} // namespace pp::calls
