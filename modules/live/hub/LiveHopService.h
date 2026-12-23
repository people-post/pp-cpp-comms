#pragma once

#include "live/hub/LiveHopPlanning.h"
#include "live/hub/LiveHopRanking.h"
#include "live/hub/LiveHopRelayDeps.h"
#include "live/hub/LiveDevice.h"
#include "live/hub/LiveSendPort.h"
#include "core/people/IContactBook.h"
#include "common/runtime/OwnerOutbox.h"

#include <memory>
#include "live/types/Names.h"

namespace pp::live {

/**
 * The device's hop service (V056, device level; calls-through-live CT001): the mesh's relay client and hop discovery
 * (`RelayDeps`), the ranked hops this device could use, and hop planning for a session's invitees and joiners (which
 * runs before the session has media; its per-session state is indexed by session id). Each session's hop path reads
 * it. On the product's owner thread (calls: the calls owner).
 */
class LiveHopService {
public:
  /**
   * `planned_hop`: the hop each session was planned on, as its product recorded it. `device`: the device's live side
   * (its relay view and send port); null: one of its own (tests). Outlives this.
   */
  LiveHopService(LiveHopPlanning::PlannedHopOf planned_hop, const IContactBook& contacts, LiveDevice* device = nullptr);
  LiveHopService(const LiveHopService&) = delete;
  LiveHopService& operator=(const LiveHopService&) = delete;

  /**
   * The mesh's relay client and hop discovery (rebound on mesh start / stop; hop paths re-read it, and take the new
   * send port, in OnRelayDepsChanged). The old client's port closes first (L015: detach dependents → rewire → rebind):
   * a frame on its way to it is waited out, and no frame reaches it after this returns.
   */
  void SetMediaRelayDeps(LiveHopRelayDeps deps) {
    device_->SetRelay(deps.AttachPorts()); // live's relay view (LiveDevice): the old port closes, a new one opens
    relay_deps_ = std::move(deps);
  }
  const LiveHopRelayDeps& RelayDeps() const { return relay_deps_; }
  /** The relay client's send port, for the hops' data planes (null: no client; closed once the deps change). */
  std::shared_ptr<LiveSendPort> RelayPort() const { return device_->Relay()->send; }

  LiveHopRanking& Ranking() { return ranking_; }
  const LiveHopRanking& Ranking() const { return ranking_; }
  LiveHopPlanning& Planning() { return planning_; }

  /** Where planning reports its probe answers. */
  void SetOutbox(OwnerOutbox<LiveHopPlanningEvent> outbox) { planning_.SetOutbox(std::move(outbox)); }
  void Handle(LiveHopPlanningEvent& event) { planning_.Handle(event); }

private:
  /** The device's live side when none was lent (tests); `device_` points at the one in use. */
  std::unique_ptr<LiveDevice> own_device_;
  LiveDevice* device_;
  LiveHopRelayDeps relay_deps_;
  LiveHopRanking ranking_;
  LiveHopPlanning planning_;
};

} // namespace pp::live
