#pragma once

#include "live/hub/LiveHopPick.h"
#include "live/hub/LiveHopPlanning.h"
#include "live/hub/LiveHopRanking.h"
#include "live/hub/LiveHopRelayDeps.h"
#include "live/hub/LiveDevice.h"
#include "live/hub/LiveRelaySeat.h"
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
  /** The relay client's send port, for the hops' data planes (null: no client; closed once the deps change). */
  std::shared_ptr<LiveSendPort> RelayPort() const { return device_->Relay()->send; }

  /** What a session's relay path takes its seat through, read at each attach (`LiveRelayPathSpec::seat_ports`). */
  LiveRelaySeat::PortsFn SeatPorts() const {
    return [this]() { return relay_deps_.AttachPorts(); };
  }

  /** The hop pick on a session's relay path: it reads this service's ranking and relay client. Both outlive it. */
  LiveHopPick PickOn(LiveRelayPath& path) const { return LiveHopPick(relay_deps_, ranking_, path); }

  // --- What this device's relay client says -----------------------------------------------------
  bool HasRelay() const { return relay_deps_.relay != nullptr; }
  /** There is one, with a dial registry beside it: a session may move onto a hop (false: the mesh is not up). */
  bool CanTakeHops() const { return relay_deps_.relay && relay_deps_.dial; }
  /** This device hosts the hop its session is on now. */
  bool HostsHop() const { return relay_deps_.relay && relay_deps_.relay->IsLocalHopAttached(); }
  /** This device may host a session's hop (a durable node; never a phone, V027). */
  bool MayHostHop() const { return relay_deps_.prefer_local_as_hop; }
  /** This device's id as a hop; empty without a relay client. */
  std::string OwnHopId() const { return ranking_.LocalPeerId(); }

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
