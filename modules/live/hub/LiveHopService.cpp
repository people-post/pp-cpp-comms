#include "live/hub/LiveHopService.h"

#include <utility>
#include "live/types/Names.h"

namespace pp::live {

LiveHopService::LiveHopService(LiveHopPlanning::PlannedHopOf planned_hop, const IContactBook& contacts,
                               LiveDevice* device)
    : own_device_(device ? nullptr : std::make_unique<LiveDevice>()),
      device_(device ? device : own_device_.get()),
      ranking_(contacts),
      planning_(std::move(planned_hop), ranking_) {
  ranking_.SetMediaRelayDeps(&relay_deps_);
  planning_.SetMediaRelayDeps(&relay_deps_);
}

} // namespace pp::live
