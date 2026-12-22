#include "calls/CallRemovedSet.h"

namespace pp::calls {

uint32_t CallRemovedSet::Count(const std::string& identity) const {
  const auto it = counts_.find(identity);
  return it == counts_.end() ? 0 : it->second;
}

uint32_t CallRemovedSet::NextRemoval(const std::string& identity) const {
  const uint32_t n = Count(identity);
  return n % 2 == 1 ? n : n + 1;
}

uint32_t CallRemovedSet::NextLift(const std::string& identity) const {
  const uint32_t n = Count(identity);
  return n % 2 == 1 ? n + 1 : n;
}

CallRemovedSet::Taken CallRemovedSet::Merge(const CallRemovalCount& count, const IsGuestHere& is_guest_here) {
  if (count.identity.empty() || count.n == 0 || count.n > kMaxCount) {
    return Taken::Same;
  }
  if (auto it = counts_.find(count.identity); it != counts_.end()) {
    if (count.n <= it->second) {
      return Taken::Same;
    }
    it->second = count.n;
    return Taken::Changed;
  }
  if (counts_.size() >= kMaxIdentities) {
    auto yields = counts_.end();
    for (auto it = counts_.begin(); it != counts_.end(); ++it) {
      if (!is_guest_here || !is_guest_here(it->first)) {
        yields = it;
        break;
      }
    }
    if (yields == counts_.end()) {
      return Taken::Full;
    }
    counts_.erase(yields);
  }
  counts_.emplace(count.identity, count.n);
  return Taken::Changed;
}

CallRemovals CallRemovedSet::Snapshot() const {
  CallRemovals out;
  out.reserve(counts_.size());
  for (const auto& [identity, n] : counts_) {
    out.push_back(CallRemovalCount{identity, n});
  }
  return out;
}

} // namespace pp::calls
