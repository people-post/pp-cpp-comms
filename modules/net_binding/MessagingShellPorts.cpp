#include "net_binding/MessagingShellPorts.h"

#include "messaging/hub/ConversationsHub.h"
#include "messaging/hub/MeshDeliveryOrchestrator.h"
#include "net_binding/HubMeshOwner.h"
#include "mesh/host/MeshHost.h"
#include "net_binding/types/Names.h"

#include <cstdio>
#include <memory>
#include <optional>

namespace pp::net_binding {
namespace {

RelayPollHealth MapRelayPollHealth(MeshDeliveryOrchestrator::RelayPollState health) {
  switch (health) {
    case MeshDeliveryOrchestrator::RelayPollState::Ok:
      return RelayPollHealth::Ok;
    case MeshDeliveryOrchestrator::RelayPollState::Failed:
      return RelayPollHealth::Failed;
    case MeshDeliveryOrchestrator::RelayPollState::Unknown:
    default:
      return RelayPollHealth::Unknown;
  }
}

} // namespace

// The status bar runs inside SDL's event watch (a live resize), where waiting for the io lock can deadlock against the
// pump posting to the UI: everything here reads what is published, never under that lock. It reads the mesh through its
// host methods: one OperatorSnapshot() — since pp-cpp-amp v7.7.1 its link count takes no io lock, and the rest are the
// services' own short locks and a post that does not wait — and AmpGuest()'s DatagramStats().

namespace {

mesh::RelayRuntimeStats RelayStatsOf(const mesh::MeshOperatorSnapshot& snap) {
  mesh::RelayRuntimeStats stats;
  stats.circuit_serving = snap.serving.circuit_relay;
  stats.media_serving = snap.serving.media_relay;
  stats.circuit = snap.circuit_relay.value_or(mesh::CircuitRelayRuntimeStats{});
  stats.media = snap.media_relay.value_or(mesh::MediaRelayRuntimeStats{});
  return stats;
}

} // namespace

mesh::RelayRuntimeStats CollectRelayRuntimeStats(mesh::MeshHost* mesh) {
  return mesh ? RelayStatsOf(mesh->OperatorSnapshot()) : mesh::RelayRuntimeStats{};
}

MeshTrafficRates MeshTrafficRatesBetween(const MeshTrafficTotals& before, const MeshTrafficTotals& now) {
  MeshTrafficRates rates;
  const double seconds = std::chrono::duration<double>(now.at - before.at).count();
  if (!before.available || !now.available || seconds <= 0.0) {
    return rates;
  }
  const auto delta = [](const uint64_t later, const uint64_t earlier) {
    return later >= earlier ? later - earlier : uint64_t{0}; // a restarted mesh counts from zero
  };
  rates.valid = true;
  rates.sent_bps = static_cast<double>(delta(now.sent_bytes, before.sent_bytes)) / seconds;
  rates.received_bps = static_cast<double>(delta(now.received_bytes, before.received_bytes)) / seconds;
  rates.relayed_bps = static_cast<double>(delta(now.relayed_bytes, before.relayed_bytes)) / seconds;
  if (const uint64_t samples = delta(now.rtt_samples, before.rtt_samples); samples > 0) {
    rates.rtt_ms = static_cast<int64_t>(delta(now.rtt_sum_ms, before.rtt_sum_ms) / samples);
  }
  if (const uint64_t sent = delta(now.reliable_sent, before.reliable_sent); sent > 0) {
    rates.resend_pct =
        100.0 * static_cast<double>(delta(now.retransmits, before.retransmits)) / static_cast<double>(sent);
  }
  return rates;
}

MeshTrafficRates MeshTrafficSampler::Sample(const MeshTrafficTotals& now) {
  if (!now.available || !last_.available || now.at - last_.at > kMaxGap) {
    last_ = now;
    rates_ = {};
  } else if (now.at - last_.at >= kMinInterval) {
    rates_ = MeshTrafficRatesBetween(last_, now);
    last_ = now;
  }
  return rates_;
}

MeshTrafficTotals CollectMeshTrafficTotals(mesh::MeshHost* mesh, const size_t links) {
  MeshTrafficTotals totals;
  totals.at = std::chrono::steady_clock::now();
  const std::optional<pp::amp::AmpGuest> amp = mesh && mesh->IsRunning() ? mesh->AmpGuest() : std::nullopt;
  if (!amp) {
    return totals;
  }
  totals.available = true;
  // The count the io lane published, not a read under the io lock (see above).
  totals.links = links;
  const pp::adp::EndpointStats traffic = amp->DatagramStats();
  totals.sent_bytes = traffic.tx_bytes;
  totals.received_bytes = traffic.rx_bytes;
  totals.reliable_sent = traffic.reliable_sent;
  totals.retransmits = traffic.retransmits;
  totals.rtt_samples = traffic.rtt_samples;
  totals.rtt_sum_ms = traffic.rtt_sum_ms;
  const mesh::MeshOperatorSnapshot snap = mesh->OperatorSnapshot();
  const mesh::RelayRuntimeStats load = RelayStatsOf(snap);
  totals.relayed_bytes = load.circuit.bytes_relayed + load.media.bytes_relayed;
  totals.parked_relays = snap.parked_relays.value_or(totals.parked_relays);
  return totals;
}

MessagingShellPorts MakeMessagingShellPorts(MessagingShellPortsDeps deps) {
  MessagingShellPorts ports;
  ports.statusbar_cluster = [deps]() -> StatusbarFacts {
    mesh::MeshHost* mesh = deps.mesh ? deps.mesh() : nullptr;
    StatusbarFacts facts;
    facts.messaging_ready = deps.messaging_ready && deps.messaging_ready();
    facts.relay_poll_health = deps.relay_poll_health ? deps.relay_poll_health() : RelayPollHealth::Unknown;
    facts.host_running = mesh && mesh->IsRunning();
    facts.last_error = deps.last_mesh_error ? deps.last_mesh_error() : std::string{};
    if (mesh) {
      const mesh::ReachabilitySnapshot reach = mesh->OperatorSnapshot().reachability;
      facts.reachability = reach.status;
      facts.has_global_ipv6 = reach.signals.has_global_ipv6;
      facts.dial_back_ok = reach.signals.dial_back_ok;
      facts.upnp_mapped = reach.signals.upnp_mapped;
    }
    facts.help_network_enabled = deps.help_network_enabled && deps.help_network_enabled();
    facts.load = deps.relay_load_stats ? deps.relay_load_stats() : mesh::RelayRuntimeStats{};
    return facts;
  };
  auto sampler = std::make_shared<MeshTrafficSampler>();
  ports.statusbar_popover = [cluster = ports.statusbar_cluster, deps, sampler]() -> StatusbarFacts {
    StatusbarFacts facts = cluster();
    if (deps.traffic_totals) {
      const MeshTrafficTotals now = deps.traffic_totals();
      facts.traffic.available = now.available;
      facts.traffic.links = now.links;
      facts.traffic.parked_relays = now.parked_relays;
      facts.traffic.rates = sampler->Sample(now);
    }
    return facts;
  };
  ports.retest_reachability = std::move(deps.retest_reachability);
  return ports;
}

MessagingShellPorts MakeMessagingShellPorts(ConversationsHub& hub, HubMeshOwner& owner) {
  MessagingShellPortsDeps deps;
  deps.mesh = [&owner]() -> mesh::MeshHost* { return owner.Host(); };
  deps.messaging_ready = [&hub]() { return hub.IsMessagingReady(); };
  deps.relay_poll_health = [&hub]() { return MapRelayPollHealth(hub.MeshMessaging().RelayPoll()); };
  deps.help_network_enabled = [&hub]() { return hub.IsHelpNetworkEnabled(); };
  deps.last_mesh_error = [&owner]() { return owner.LastError(); };
  deps.retest_reachability = [&owner]() { owner.RunReachabilityProbe(false); };
  deps.relay_load_stats = [&owner]() { return CollectRelayRuntimeStats(owner.Host()); };
  deps.traffic_totals = [&owner]() { return CollectMeshTrafficTotals(owner.Host(), owner.LinkCount()); };
  return MakeMessagingShellPorts(std::move(deps));
}

MessagingShellPorts MakeMessagingShellPorts(ConversationsHub& hub) {
  MessagingShellPortsDeps deps;
  deps.mesh = [&hub]() -> mesh::MeshHost* { return hub.Mesh(); };
  deps.messaging_ready = [&hub]() { return hub.IsMessagingReady(); };
  deps.relay_poll_health = [&hub]() { return MapRelayPollHealth(hub.MeshMessaging().RelayPoll()); };
  deps.help_network_enabled = [&hub]() { return hub.IsHelpNetworkEnabled(); };
  deps.last_mesh_error = [&hub]() { return hub.LastMeshError(); };
  deps.retest_reachability = [&hub]() { hub.RunReachabilityProbe(false); };
  deps.relay_load_stats = [&hub]() { return CollectRelayRuntimeStats(hub.Mesh()); };
  deps.traffic_totals = [&hub]() { return CollectMeshTrafficTotals(hub.Mesh(), hub.MeshLinkCount()); };
  return MakeMessagingShellPorts(std::move(deps));
}

} // namespace pp::net_binding
