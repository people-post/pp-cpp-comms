#include "live/hub/LiveMeshValues.h"

#include <utility>

namespace pp::live {

LiveRelayQuote LiveRelayQuoteOf(const mesh::MediaRelayQuote& quote) {
  LiveRelayQuote out;
  out.ok = quote.ok;
  out.error = quote.error;
  out.quote_id = quote.quote_id;
  out.a_up_bps = quote.a_up_bps;
  out.a_down_bps = quote.a_down_bps;
  out.b_up_bps = quote.b_up_bps;
  out.b_down_bps = quote.b_down_bps;
  out.pricing_mode = quote.pricing_mode;
  out.rate = quote.rate;
  out.ceiling_bytes = quote.ceiling_bytes;
  out.ceiling_amount = quote.ceiling_amount;
  out.video_levels = quote.video_levels;
  out.data = quote.data;
  out.publishers = quote.publishers;
  return out;
}

std::function<Roe<void>(const mesh::MediaRelayQuote&)> MeshQuoteGate(LiveQuoteGate gate) {
  if (!gate) {
    return {};
  }
  return [gate = std::move(gate)](const mesh::MediaRelayQuote& quote) { return gate(LiveRelayQuoteOf(quote)); };
}

LivePunchSignal LivePunchSignalOf(const mesh::PunchSignal& signal) {
  return LivePunchSignal{signal.epoch_id, signal.window_ms, signal.addrs, signal.peer_id};
}

mesh::PunchSignal MeshPunchSignal(const LivePunchSignal& signal) {
  mesh::PunchSignal out;
  out.epoch_id = signal.epoch_id;
  out.window_ms = signal.window_ms;
  out.addrs = signal.addrs;
  out.peer_id = signal.peer_id;
  return out;
}

LiveNetworkChange LiveNetworkChangeOf(const MobilityAttachment& attachment,
                                      const mesh::LocalNetworkChange* mesh_change) {
  LiveNetworkChange change;
  change.attachment = attachment;
  if (mesh_change) {
    change.changed = mesh_change->attachment_changed;
    change.moved = mesh::DecideLocalNetworkReaction(*mesh_change).probe_links;
  }
  return change;
}

namespace {

mesh::CircuitStandbyPriority MeshStandbyPriority(const LiveStandbyPriority priority) {
  switch (priority) {
    case LiveStandbyPriority::High:
      return mesh::CircuitStandbyPriority::High;
    case LiveStandbyPriority::Medium:
      return mesh::CircuitStandbyPriority::Medium;
    case LiveStandbyPriority::Low:
      return mesh::CircuitStandbyPriority::Low;
  }
  return mesh::CircuitStandbyPriority::Low;
}

/** The pair policy's part of a reach: relay-only, the punch, the race and the peer's relays (a reach only). */
void ApplyPathPolicy(mesh::PeerReachRequest& request, const LivePairIntent& intent, const LivePathPolicy& policy) {
  const bool reach = request.mode == mesh::PeerReachMode::Reach;
  request.exclude_direct = policy.relay_only;
  request.allow_punch = policy.punch_at_start;
  request.race_circuit = policy.race_circuit_at_start && reach;
  if (reach) {
    request.advertised_relays = intent.advertised_relays;
  }
}

} // namespace

LiveRelayHealth LiveRelayHealthOf(const mesh::MediaRelayClientHealth& relay) {
  LiveRelayHealth health;
  health.attached = relay.attached;
  health.link = LiveLinkCounters{.available = relay.link_available,
                                 .link_id = relay.link_id,
                                 .reliable_sent = relay.reliable_sent,
                                 .retransmits = relay.retransmits,
                                 .srtt_ms = relay.srtt_ms};
  return health;
}

mesh::PeerReachPorts MeshReachPorts(const LivePairReachDeps& deps) {
  return {deps.dial, deps.circuit_reach, deps.lane, deps.local_listen_addrs, deps.now_ms};
}

mesh::PeerReachRequest MeshReachRequest(const LivePairReachCase reach_case, const LivePairIntent& intent,
                                        const LivePathPolicy& policy) {
  mesh::PeerReachRequest request;
  request.keys = intent.peer_keys;
  const mesh::PeerReachMode by_role = intent.offerer ? mesh::PeerReachMode::Reach : mesh::PeerReachMode::Await;
  switch (reach_case) {
    case LivePairReachCase::Connect:
      request.mode = by_role;
      ApplyPathPolicy(request, intent, policy);
      request.exclude_direct = intent.insist_relayed || request.exclude_direct;
      if (!intent.offerer) {
        request.await_hold_ms = intent.await_hold_ms;
      }
      break;
    case LivePairReachCase::AnswererDial:
    case LivePairReachCase::Reanchor:
      request.mode = mesh::PeerReachMode::Reach;
      ApplyPathPolicy(request, intent, policy);
      break;
    case LivePairReachCase::Standby:
      request.mode = mesh::PeerReachMode::Reach;
      request.exclude_direct = true;
      request.circuit_standby_priority = MeshStandbyPriority(StandbyPriorityFor(policy, intent.on_punched_link));
      break;
    case LivePairReachCase::TxOnlyEscalate:
      request.mode = by_role;
      request.exclude_direct = true;
      break;
  }
  return request;
}

LivePairLink LivePairLinkOf(const mesh::PeerLinkKind kind) {
  switch (kind) {
    case mesh::PeerLinkKind::Direct:
      return LivePairLink{LiveLinkKind::Direct, false};
    case mesh::PeerLinkKind::Punched:
      return LivePairLink{LiveLinkKind::Direct, true};
    case mesh::PeerLinkKind::Relayed:
      return LivePairLink{LiveLinkKind::Relayed, false};
    case mesh::PeerLinkKind::Unknown:
      break;
  }
  return LivePairLink{};
}

} // namespace pp::live
