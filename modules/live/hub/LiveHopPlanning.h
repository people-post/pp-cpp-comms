#pragma once

#include "common/Module.h"
#include "live/hub/LiveHopPlan.h"
#include "live/LiveHopTypes.h"
#include "live/LiveIds.h"
#include "live/hub/LiveHopRanking.h"
#include "common/runtime/OwnerOutbox.h"
#include "live/hub/LiveHopRelayDeps.h"

#include <cstdint>
#include <functional>
#include <map>
#include <variant>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

/** Hop planning's own events (V050). */
namespace live_hop_planning_event {

/** A hop quote probe answered (from a worker / I/O); `round` names the invitation's probe round. */
struct ProbeAnswered {
  std::string call_id;
  uint64_t round = 0;
  std::string hop_peer_id;
  bool ok = false;
  std::string error;
};

} // namespace live_hop_planning_event

using LiveHopPlanningEvent = std::variant<live_hop_planning_event::ProbeAnswered>;

/**
 * V050 group hop planning: the initiator plans one hop for everyone it invites; each invitee probes
 * it (and a couple of other ranked hops) while invited and reports in its answer; at the first
 * group migrate the plan is kept, adjusted once, or the joiner refused; later hop hints skip hops a
 * member reported unreachable. Per-call state is bounded (one ringing / group call in practice).
 * Calls owner.
 */
class LiveHopPlanning : public Module {
public:
  /** At the first group migrate. */
  struct JoinOutcome {
    enum class Action {
      Proceed,
      /** No hop every participant reaches: refuse the joiner (no migration now). */
      RefuseJoiner,
    };
    Action action = Action::Proceed;
    /** The one adjustment: the group's new planned hop, for the caller to record on the session. */
    std::optional<LivePlannedHop> adjusted_plan;
  };

  /** The hop a session was planned on, as its product recorded it (none: no plan). */
  using PlannedHopOf = std::function<std::optional<LivePlannedHop>(const LiveSessionId& session)>;

  LiveHopPlanning(PlannedHopOf planned_hop, const LiveHopRanking& ranking);

  void SetMediaRelayDeps(const LiveHopRelayDeps* deps) { deps_ = deps; }
  /** Where planning reports its probe answers (its parent binds it). */
  void SetOutbox(OwnerOutbox<LiveHopPlanningEvent> outbox) { outbox_ = std::move(outbox); }
  /** An answer it reported, back from the calls owner's queue. */
  void Handle(LiveHopPlanningEvent& event);

  /**
   * The hop to plan for everyone the initiator invites (joined or not) — same ranking as SoftMigrate
   * PickHop with the scope inferred from the invitees (unknown → Wide → org seed). No quote, no
   * attach. nullopt when no candidate.
   */
  std::optional<LivePlannedHop> Plan(const std::vector<std::string>& invitees, const std::string& local_identity) const;
  /**
   * Invitee, ringing: quote the planned hop and up to two other ranked hops; the results feed
   * `ReportForAccept`. A private planned-hop MA off our LAN counts as unreachable (the same rule a
   * guest applies to a seat notice). No-op without a planned hop.
   */
  void ProbeInvite(const std::string& call_id);
  /** Planned-hop reachability + reached hops for our answer (unknown while pending). */
  LiveHopReport ReportForAccept(const std::string& call_id) const;
  /** Initiator: what a joiner reported in its answer. */
  void NoteAcceptReport(const std::string& call_id, const std::string& identity, const LiveHopReport& report);
  /** Initiator: `identity` could not attach to `hop`: out of its reach for as long as it stays in the call. */
  void NoteAttachFailed(const std::string& call_id, const std::string& identity, const std::string& hop);
  /** Initiator: `identity` came into the call, not being in it: what it failed on in an earlier stay is forgotten. */
  void NoteNewStay(const std::string& call_id, const std::string& identity);

  /**
   * The first group migrate with these joined remotes: keep the planned hop, make the one adjustment
   * (the session's new planned hop, returned to be recorded), or refuse the joiner. Settled once per call.
   */
  JoinOutcome ResolveAtJoin(const std::string& call_id, const std::string& joiner_identity,
                            const std::vector<std::string>& joined_remotes);
  /**
   * Where `guest`, who failed on a hop, may meet the group: `hops` (in order) without those `guest` failed to attach to,
   * and those one of `others` reported unreachable or failed to attach to. An unknown one stays, and so does one the
   * group is on already (`group_is_on`), whatever the others said: that is no move. Each failure takes a hop away, so
   * the moves end; who left or was refused is not in `others` and limits nobody.
   */
  std::vector<std::string> UsableForMove(const std::string& call_id, const std::string& guest,
                                         const std::vector<std::string>& others, const std::vector<std::string>& hops,
                                         const std::function<bool(const std::string& hop)>& group_is_on) const;
  /** The call's group hop is no longer settled (its media stopped). */
  void Forget(const std::string& call_id) {
    resolved_.erase(call_id);
    attach_failures_.erase(call_id);
  }

private:
  void QuoteProbe(const std::string& call_id, const std::string& hop_peer_id, const std::string& hop_multiaddr);
  void OnProbeAnswered(const live_hop_planning_event::ProbeAnswered& answer);

  PlannedHopOf planned_hop_;
  const LiveHopRanking& ranking_;
  const LiveHopRelayDeps* deps_ = nullptr;
  /** Invitee: hop PeerId → quote ok (nullopt while in flight), per call. */
  std::unordered_map<std::string, std::map<std::string, std::optional<bool>>> probes_;
  std::unordered_map<std::string, std::string> probe_planned_hop_;
  /** Initiator: joiner identity → its accept report, per call. */
  std::unordered_map<std::string, std::map<std::string, LiveHopReport>> accept_reports_;
  /** Initiator: identity → the hops it failed to attach to in this stay, per call. */
  std::unordered_map<std::string, std::map<std::string, std::set<std::string>>> attach_failures_;
  /** Calls whose first group hop is settled (planned kept or the one adjustment made). */
  std::unordered_set<std::string> resolved_;
  /** Per call: the invite's probe round (an answer from an earlier round is stale). */
  std::unordered_map<std::string, uint64_t> probe_round_;
  OwnerOutbox<LiveHopPlanningEvent> outbox_;
};

} // namespace pp::live
