#pragma once

#include <cstddef>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "net_binding/types/Names.h"

namespace pp::net_binding {

/**
 * The addresses our contacts' devices were last registered with, by PeerId: what the node's dial book is given again
 * when it no longer has a device (the book is bounded and shared with everything else the node dials). Bounded itself: of
 * more than kMaxDevices the one noted or read for a dial longest ago goes, and each keeps its first kMaxAddresses.
 * Thread-safe.
 */
class KeptAddresses {
public:
  /** More devices than a dial book holds, so one the book let go is still here. */
  static constexpr size_t kMaxDevices = 4096;
  /** As many candidates as the dial book takes for a key. */
  static constexpr size_t kMaxAddresses = 16;

  /** `multiaddrs` (best first) are where `peer_id` listens, in place of what was kept for it; an empty list changes nothing. */
  void Keep(const std::string& peer_id, const std::vector<std::string>& multiaddrs);
  bool Has(const std::string& peer_id) const;
  /** `peer_id`'s addresses for a dial, best first (none: not kept); it counts as used now. */
  std::vector<std::string> ForDial(const std::string& peer_id);

private:
  using Entry = std::pair<std::string, std::vector<std::string>>;

  mutable std::mutex mu_;
  std::list<Entry> entries_;                                          // most recently used first; mu_
  std::unordered_map<std::string, std::list<Entry>::iterator> by_id_; // mu_
};

} // namespace pp::net_binding
