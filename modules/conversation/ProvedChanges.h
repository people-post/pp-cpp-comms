#pragma once

#include "conversation/GroupChange.h"

#include "core/people/AccountCard.h"

#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_set>
#include "conversation/types/Names.h"

namespace pp::conversation {

/**
 * The changes whose signature this process has checked and found good, so that a roster recomputed over the changes held
 * checks each of them once. What is remembered is the exact check: the device's key, the bytes signed and the signature.
 * Another signature under the same change id, or the same change by another key, is checked for itself; a bad one is
 * never remembered. Thread-safe.
 */
class ProvedChanges {
public:
  /** At most this many: the oldest goes first, and is checked again when met. */
  static constexpr size_t kMost = 16'384;

  /** Whether `device` signed `change`, whose id is `id` (group_change::Id). */
  bool Proves(const GroupChange& change, const std::string& id, const AccountCardDevice& device);
  /** How many signatures were checked, not remembered. */
  size_t Checked() const;

private:
  mutable std::mutex mutex_;
  std::unordered_set<std::string> good_;
  std::deque<std::string> order_;
  size_t checked_ = 0;
};

} // namespace pp::conversation
