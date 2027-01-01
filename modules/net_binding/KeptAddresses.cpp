#include "net_binding/KeptAddresses.h"

#include <algorithm>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

void KeptAddresses::Keep(const std::string& peer_id, const std::vector<std::string>& multiaddrs) {
  if (peer_id.empty() || multiaddrs.empty()) {
    return;
  }
  std::vector<std::string> kept(
      multiaddrs.begin(), multiaddrs.begin() + static_cast<std::ptrdiff_t>(std::min(multiaddrs.size(), kMaxAddresses)));
  std::lock_guard lock(mu_);
  if (const auto it = by_id_.find(peer_id); it != by_id_.end()) {
    it->second->second = std::move(kept);
    entries_.splice(entries_.begin(), entries_, it->second);
    return;
  }
  if (entries_.size() >= kMaxDevices) {
    by_id_.erase(entries_.back().first);
    entries_.pop_back();
  }
  entries_.emplace_front(peer_id, std::move(kept));
  by_id_.emplace(peer_id, entries_.begin());
}

bool KeptAddresses::Has(const std::string& peer_id) const {
  std::lock_guard lock(mu_);
  return by_id_.contains(peer_id);
}

std::vector<std::string> KeptAddresses::ForDial(const std::string& peer_id) {
  std::lock_guard lock(mu_);
  const auto it = by_id_.find(peer_id);
  if (it == by_id_.end()) {
    return {};
  }
  entries_.splice(entries_.begin(), entries_, it->second);
  return it->second->second;
}

} // namespace pp::net_binding
