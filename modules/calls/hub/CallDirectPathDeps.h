#pragma once

#include "live/types/ILiveTransport.h"
#include "live/LivePathPolicy.h"
#include "live/hub/LivePairReachDeps.h"

#include <functional>
#include <string>
#include <vector>
#include "calls/types/Names.h"

namespace pp::calls {

/**
 * What the 1:1 path runs on, handed to the device (CallDevice builds each call's path from it) when mesh media is
 * wired: the call-media transport (not owned) and what the pair reaches through (live's), the rendezvous
 * seed hooks, and this pair's path policy.
 */
struct CallDirectPathDeps {
  ILiveTransport* transport = nullptr;
  LivePairReachDeps reach;
  std::function<void()> seed_warm;
  std::function<void()> seed_reserve;
  /** The pair's path policy per call (the stack's): the device's `CallLivePolicy` answers each 1:1 path's ask with it. */
  std::function<LivePathPolicy(const std::string& call_id)> path_policy;
  /** H013: the relays the call's answerer said it is parked on (its CallAccept); the caller tries them first. */
  std::function<std::vector<std::string>(const std::string& call_id)> advertised_relays;

  bool IsUsable() const { return transport && reach.IsUsable(); }
};

} // namespace pp::calls
