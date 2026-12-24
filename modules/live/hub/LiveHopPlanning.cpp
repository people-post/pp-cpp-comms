#include "live/hub/LiveHopPlanning.h"

#include "mesh/types/MeshHopDial.h"
#include "mesh/media_plane/MediaRelayAttach.h"

#include <algorithm>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include "live/types/Names.h"
#include "common/LogText.h"

namespace pp::live {

namespace {

/** One ringing / group call at a time in practice: keep the per-call maps bounded. */
constexpr size_t kMaxTrackedCalls = 4;
/** Ranked hops an invitee probes besides the planned one. */
constexpr size_t kOtherProbedHops = 2;
/** Hops one member may fail on in a call (it names them): past this, every hop counts as failed. */
constexpr size_t kMaxFailedHops = 16;

} // namespace

LiveHopPlanning::LiveHopPlanning(PlannedHopOf planned_hop, const LiveHopRanking& ranking)
    : planned_hop_(std::move(planned_hop)), ranking_(ranking) {
  redirectLogger("LiveHopPlanning");
}

void LiveHopPlanning::Handle(LiveHopPlanningEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, live_hop_planning_event::ProbeAnswered>) {
          OnProbeAnswered(e);
        } else {
          static_assert(!sizeof(E), "handle every LiveHopPlanningEvent");
        }
      },
      event);
}

void LiveHopPlanning::OnProbeAnswered(const live_hop_planning_event::ProbeAnswered& answer) {
  const auto round = probe_round_.find(answer.call_id);
  auto probes = probes_.find(answer.call_id);
  if (round == probe_round_.end() || round->second != answer.round || probes == probes_.end()) {
    return; // a probe round since replaced (or dropped)
  }
  probes->second[answer.hop_peer_id] = answer.ok;
  log().info << "hop probe call_id=" << pp::logging::LogId(answer.call_id)
             << " hop=" << pp::logging::LogId(answer.hop_peer_id) << " ok=" << (answer.ok ? 1 : 0)
             << (answer.ok ? "" : " err=" + answer.error);
}

std::optional<LivePlannedHop> LiveHopPlanning::Plan(const std::vector<std::string>& invitees,
                                                    const std::string& local_identity) const {
  if (!deps_ || !deps_->relay) {
    return std::nullopt;
  }
  std::vector<std::string> remotes;
  for (const std::string& identity : invitees) {
    if (!identity.empty() && identity != local_identity) {
      remotes.push_back(identity);
    }
  }
  const std::string local_peer_id = ranking_.LocalPeerId();
  const std::string local_ma = ranking_.LocalAdvertiseMa(local_peer_id);
  const LiveHopScope scope = ranking_.ScopeForPeers(remotes);
  const bool lan_ok = ranking_.LanConfirmedForPeers(remotes);
  const bool prefer_local = deps_->prefer_local_as_hop && deps_->relay->IsStarted() && !local_peer_id.empty();
  const auto ranked = SelectMediaHop(ranking_.Ranked(), scope, local_peer_id, prefer_local, local_ma, lan_ok);
  for (const mesh::MeshHopCandidate& hop : ranked) {
    if (!hop.peer_id.empty()) {
      LivePlannedHop planned{hop.peer_id, hop.multiaddr.empty() ? ranking_.HopMultiaddr(hop.peer_id) : hop.multiaddr};
      log().info << "planned hop=" << pp::logging::LogId(planned.peer_id) << " scope=" << static_cast<int>(scope)
                 << " invitees=" << remotes.size();
      return planned;
    }
  }
  return std::nullopt;
}

void LiveHopPlanning::ProbeInvite(const std::string& call_id) {
  const std::optional<LivePlannedHop> plan = planned_hop_ ? planned_hop_(call_id) : std::nullopt;
  if (!plan || !deps_ || !deps_->relay) {
    return;
  }
  const LivePlannedHop planned = *plan;
  if (probes_.size() > kMaxTrackedCalls) {
    probes_.clear();
    probe_planned_hop_.clear();
    probe_round_.clear();
  }
  probes_[call_id].clear();
  ++probe_round_[call_id]; // answers to an earlier round are stale
  probe_planned_hop_[call_id] = planned.peer_id;
  const bool private_off_lan = !planned.multiaddr.empty() && mesh::MultiaddrHasPrivateIpv4Host(planned.multiaddr) &&
                               !(GuestMayDialPrivateHopMa(planned.multiaddr, ranking_.LocalAdvertiseMas()) &&
                                 deps_->peer_lan_confirmed && deps_->peer_lan_confirmed(planned.peer_id));
  if (private_off_lan) {
    probes_[call_id][planned.peer_id] = false;
  } else {
    QuoteProbe(call_id, planned.peer_id, planned.multiaddr);
  }
  const std::string local_peer_id = ranking_.LocalPeerId();
  size_t others = 0;
  for (const mesh::MeshHopCandidate& hop : ranking_.Ranked()) {
    if (others >= kOtherProbedHops) {
      break;
    }
    if (hop.peer_id.empty() || hop.peer_id == planned.peer_id || hop.peer_id == local_peer_id || !hop.dialable) {
      continue;
    }
    QuoteProbe(call_id, hop.peer_id, hop.multiaddr);
    ++others;
  }
}

void LiveHopPlanning::QuoteProbe(const std::string& call_id, const std::string& hop_peer_id,
                                 const std::string& hop_multiaddr) {
  probes_[call_id][hop_peer_id] = std::nullopt;
  mesh::MediaRelayAttachRequest request;
  request.hop_peer_id = hop_peer_id;
  request.hop_multiaddr = hop_multiaddr;
  request.session_id = call_id;
  request.quote.session_id = call_id;
  request.quote.participants = 3; // a group is what this hop would serve
  // Edge: the quote answers on a worker / I/O — it only reports.
  auto done = [outbox = outbox_, call_id, round = probe_round_[call_id],
               hop_peer_id](mesh::MediaRelayRoe<mesh::MediaRelayQuote> quote) {
    const bool ok = quote && quote->ok;
    outbox.Emit(live_hop_planning_event::ProbeAnswered{
        call_id, round, hop_peer_id, ok, ok ? std::string() : (quote ? quote->error : quote.error().message)});
  };
  // Same reach steps as a real attach (register, circuit when not dialable), then quote only.
  mesh::QuoteMediaRelayAsync(deps_->AttachPorts(), std::move(request), std::move(done));
}

LiveHopReport LiveHopPlanning::ReportForAccept(const std::string& call_id) const {
  auto probes = probes_.find(call_id);
  auto planned = probe_planned_hop_.find(call_id);
  if (probes == probes_.end() || planned == probe_planned_hop_.end()) {
    return {};
  }
  return BuildHopReport(probes->second, planned->second);
}

void LiveHopPlanning::NoteAcceptReport(const std::string& call_id, const std::string& identity,
                                       const LiveHopReport& report) {
  if (call_id.empty() || identity.empty()) {
    return;
  }
  if (accept_reports_.size() > kMaxTrackedCalls && accept_reports_.count(call_id) == 0) {
    accept_reports_.clear();
  }
  accept_reports_[call_id][identity] = report;
}

void LiveHopPlanning::NoteNewStay(const std::string& call_id, const std::string& identity) {
  if (auto failures = attach_failures_.find(call_id); failures != attach_failures_.end()) {
    failures->second.erase(identity);
  }
}

void LiveHopPlanning::NoteAttachFailed(const std::string& call_id, const std::string& identity,
                                       const std::string& hop) {
  if (call_id.empty() || identity.empty() || hop.empty()) {
    return;
  }
  if (attach_failures_.size() > kMaxTrackedCalls && attach_failures_.count(call_id) == 0) {
    attach_failures_.clear();
  }
  if (auto& hops = attach_failures_[call_id][identity]; hops.size() < kMaxFailedHops) {
    hops.insert(hop);
  }
}

LiveHopPlanning::JoinOutcome LiveHopPlanning::ResolveAtJoin(const std::string& call_id,
                                                            const std::string& joiner_identity,
                                                            const std::vector<std::string>& joined_remotes) {
  if (resolved_.count(call_id) != 0) {
    return {}; // one resolution (and at most one adjustment) per call
  }
  const std::optional<LivePlannedHop> plan = planned_hop_ ? planned_hop_(call_id) : std::nullopt;
  if (!plan) {
    return {};
  }
  if (resolved_.size() > kMaxTrackedCalls) {
    resolved_.clear();
  }
  GroupHopJoinInput in;
  in.planned_hop = plan->peer_id;
  // Only what this device can dial: a pick skips the others, and could end on the hop someone refused.
  in.ranked_hops = ranking_.DialableHopIds();
  if (auto reports = accept_reports_.find(call_id); reports != accept_reports_.end()) {
    for (const std::string& identity : joined_remotes) {
      if (auto it = reports->second.find(identity); it != reports->second.end()) {
        in.reports[identity] = it->second;
      }
    }
  }
  const GroupHopJoinDecision decision = DecideGroupHopAtJoin(in);
  if (decision.action != GroupHopAtJoin::RefuseJoiner) {
    // The group's hop is settled; later joins go through the attach-failure repick instead.
    resolved_.insert(call_id);
  }
  switch (decision.action) {
    case GroupHopAtJoin::UsePlanned:
      return {};
    case GroupHopAtJoin::UseAlternative: {
      // The one adjustment replaces the plan (not a re-pick): SoftMigrate ranks the planned hop first.
      log().info << "group hop adjustment call_id=" << pp::logging::LogId(call_id) << " planned=" << in.planned_hop
                 << " → " << decision.hop << " (a participant cannot use the planned hop: unreachable or full)";
      return JoinOutcome{JoinOutcome::Action::Proceed,
                         LivePlannedHop{decision.hop, ranking_.HopMultiaddr(decision.hop)}};
    }
    case GroupHopAtJoin::RefuseJoiner:
      log().warning << "group hop: no hop every participant reaches — refuse joiner="
                    << pp::logging::LogId(joiner_identity) << " call_id=" << pp::logging::LogId(call_id)
                    << " planned=" << in.planned_hop << " ranked=" << in.ranked_hops.size()
                    << " reports=" << in.reports.size();
      return JoinOutcome{JoinOutcome::Action::RefuseJoiner, std::nullopt};
  }
  return {};
}

std::vector<std::string> LiveHopPlanning::UsableForMove(
    const std::string& call_id, const std::string& guest, const std::vector<std::string>& others,
    const std::vector<std::string>& hops, const std::function<bool(const std::string& hop)>& group_is_on) const {
  const auto reports = accept_reports_.find(call_id);
  const auto failures = attach_failures_.find(call_id);
  const auto failed_on = [&](const std::string& identity, const std::string& hop) {
    if (failures == attach_failures_.end()) {
      return false;
    }
    const auto theirs = failures->second.find(identity);
    return theirs != failures->second.end() &&
           (theirs->second.contains(hop) || theirs->second.size() >= kMaxFailedHops);
  };
  const auto ruled_out = [&](const std::string& identity, const std::string& hop) {
    if (failed_on(identity, hop)) {
      return true;
    }
    if (reports == accept_reports_.end()) {
      return false;
    }
    const auto theirs = reports->second.find(identity);
    return theirs != reports->second.end() && !NobodyReportedUnreachable(hop, {*theirs});
  };
  std::vector<std::string> out;
  for (const std::string& hop : hops) {
    const bool usable =
        !failed_on(guest, hop) &&
        (group_is_on(hop) || std::none_of(others.begin(), others.end(),
                                          [&](const std::string& identity) { return ruled_out(identity, hop); }));
    if (usable) {
      out.push_back(hop);
    } else {
      log().info << "hop hint: " << pp::logging::LogId(hop)
                 << " skipped — out of a member's reach call_id=" << pp::logging::LogId(call_id);
    }
  }
  return out;
}

} // namespace pp::live
