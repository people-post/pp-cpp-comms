#include "live/hub/LiveHopPick.h"

#include "live/hub/LiveHopPlan.h"
#include "live/hub/LiveHopRanking.h"
#include "live/hub/LiveHopRelayDeps.h"
#include "live/hub/LiveRelayPath.h"

#include "common/LogText.h"

#include <algorithm>
#include <memory>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {

/** The ranked relays (the mesh's candidates: live's binding, never a product's word). */
struct LiveHopPick::Ranked {
  std::vector<mesh::MeshHopCandidate> hops;
};

struct LiveHopPick::Walking {
  LiveHopAsk ask;
  std::string local_peer_id;
  std::vector<mesh::MeshHopCandidate> ranked;
  Hooks hooks;
  Result result;
  Done done;
};

LiveHopPick::LiveHopPick(const LiveHopRelayDeps& deps, const LiveHopRanking& ranking, LiveRelayPath& path)
    : deps_(deps), ranking_(ranking), path_(path) {
  redirectLogger("LiveHopPick");
}

std::string LiveHopPick::LocalPeerId() const {
  if (deps_.relay) {
    if (auto pid = deps_.relay->LocalPeerIdBase58()) {
      return *pid;
    }
  }
  return {};
}

LiveHopPick::Ranked LiveHopPick::Rank(const LiveHopAsk& ask) const {
  const std::string local_peer_id = LocalPeerId();
  const std::string local_ma = ranking_.LocalAdvertiseMa(local_peer_id);
  const LiveHopScope hop_scope = ranking_.ScopeForPeers(ask.peer_identities);
  const bool lan_ok = ranking_.LanConfirmedForPeers(ask.peer_identities);
  const bool prefer_local_flag =
      deps_.prefer_local_as_hop && deps_.relay && deps_.relay->IsStarted() && !local_peer_id.empty();
  if (prefer_local_flag && local_ma.empty()) {
    log().warning << "PreferLocal skipped: no advertise multiaddr for local hop";
  }
  auto ranked = SelectMediaHop(ranking_.Ranked(), hop_scope, local_peer_id, prefer_local_flag, local_ma, lan_ok);
  log().info << "SoftMigrate PickHop scope=" << static_cast<int>(hop_scope) << " lan_ok=" << (lan_ok ? 1 : 0)
             << " prefer_local=" << (prefer_local_flag ? 1 : 0)
             << " first=" << pp::logging::LogId((ranked.empty() ? "" : ranked.front().peer_id))
             << " call_id=" << pp::logging::LogId(ask.session_id);
  if (!ask.prefer_hop.empty()) {
    ranked = PreferNamedHopFirst(std::move(ranked), ask.prefer_hop);
  } else if (ask.planned_hop && !ask.planned_hop->peer_id.empty()) {
    ranked = PlannedHopFirst(std::move(ranked), *ask.planned_hop);
    log().info << "SoftMigrate planned hop first=" << pp::logging::LogId(ask.planned_hop->peer_id)
               << " call_id=" << pp::logging::LogId(ask.session_id);
  }
  if (!ask.avoid_hop.empty()) {
    ranked.erase(std::remove_if(ranked.begin(), ranked.end(),
                                [&](const mesh::MeshHopCandidate& hop) { return hop.peer_id == ask.avoid_hop; }),
                 ranked.end());
  }
  return Ranked{std::move(ranked)};
}

void LiveHopPick::Walk(const LiveHopAsk& ask, Hooks hooks, Done done) {
  auto walk = std::make_shared<Walking>();
  walk->ask = ask;
  walk->local_peer_id = LocalPeerId();
  walk->ranked = Rank(ask).hops;
  walk->hooks = std::move(hooks);
  walk->done = std::move(done);
  if (walk->ranked.empty()) {
    walk->done(std::move(walk->result));
    return;
  }
  if (walk->hooks.walking) {
    walk->hooks.walking();
  }
  walk->result.failures.reserve(walk->ranked.size());
  Try(std::move(walk), 0);
}

void LiveHopPick::Handle(LiveHopPickEvent& event) {
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, live_hop_pick_event::Continue>) {
          steps_.Run(e.id);
        } else {
          static_assert(!sizeof(E), "handle every LiveHopPickEvent");
        }
      },
      event);
}

void LiveHopPick::Try(std::shared_ptr<Walking> walk, const size_t index) {
  if (!path_.IsGenerationCurrent(walk->ask.expected_gen)) {
    log().info << "SoftMigrate abort mid-pick stale gen want=" << walk->ask.expected_gen
               << " have=" << path_.Generation();
    walk->result.stale = true;
    walk->done(std::move(walk->result));
    return;
  }
  if (index >= walk->ranked.size()) {
    walk->done(std::move(walk->result));
    return;
  }
  const mesh::MeshHopCandidate& hop = walk->ranked[index];
  const bool self_hop = !walk->local_peer_id.empty() && hop.peer_id == walk->local_peer_id;
  // Directory/org seeds publish MAs before Amp address-book learn — register then dial.
  if (!self_hop && deps_.dial && !hop.multiaddr.empty() && !deps_.dial->IsDialable(hop.peer_id)) {
    (void)deps_.dial->RegisterEndpoint(hop.peer_id, hop.multiaddr);
  }
  if (!self_hop && deps_.circuit_reach && deps_.dial && !deps_.dial->IsDialable(hop.peer_id)) {
    // Edge: the reach answers on another thread — it only reports; the pick goes on as the next event.
    const uint64_t id = steps_.Store([this, walk, index]() { Attach(walk, index); });
    deps_.circuit_reach->TryEnsureHopReachableAsync(
        hop.peer_id, [outbox = outbox_, id](mesh::CircuitReachRoe) { outbox.Emit(live_hop_pick_event::Continue{id}); });
    return;
  }
  Attach(std::move(walk), index);
}

void LiveHopPick::Attach(std::shared_ptr<Walking> walk, const size_t index) {
  const mesh::MeshHopCandidate& hop = walk->ranked[index];
  const bool self_hop = !walk->local_peer_id.empty() && hop.peer_id == walk->local_peer_id;
  if (!self_hop && (!deps_.dial || !deps_.dial->IsDialable(hop.peer_id))) {
    const std::string detail = "hop not dialable (hop=" + hop.peer_id + ")";
    walk->result.failures.push_back(detail);
    log().warning << "SoftMigrate skip: " << detail;
    Try(std::move(walk), index + 1);
    return;
  }
  std::string hop_ma = hop.multiaddr;
  if (hop_ma.empty() && deps_.dial) {
    if (auto ma = deps_.dial->PreferredMultiaddr(hop.peer_id)) {
      hop_ma = *ma;
    }
  }
  log().info << "SoftMigrate try hop=" << pp::logging::LogId(hop.peer_id)
             << " affinity=" << static_cast<int>(hop.affinity) << " ma=" << (hop_ma.empty() ? "(circuit)" : hop_ma);
  // The dial starts inside the product's attach (one take in flight). If another hop is already dialing, skip this
  // candidate so the pick does not stall on a coalesced no-op.
  if (!path_.DialingRelay().empty() && path_.DialingRelay() != hop.peer_id) {
    log().info << "SoftMigrate defer hop (a dial in flight) call_id=" << pp::logging::LogId(walk->ask.session_id)
               << " hop=" << pp::logging::LogId(hop.peer_id)
               << " in_flight=" << pp::logging::LogId(path_.DialingRelay());
    Try(std::move(walk), index + 1);
    return;
  }
  path_.SetAttachingRelay(hop.peer_id);
  LiveHopTry attempt{hop.peer_id, hop_ma, self_hop};
  if (walk->hooks.trying) {
    walk->hooks.trying(attempt);
  }
  auto attach = walk->hooks.attach;
  attach(attempt,
         [this, walk, index, attempt](Roe<void> attached) { OnAttached(walk, index, attempt, std::move(attached)); });
}

void LiveHopPick::OnAttached(const std::shared_ptr<Walking>& walk, const size_t index, const LiveHopTry& hop,
                             Roe<void> attached) {
  if (!attached) {
    std::string detail = attached.error().message;
    if (detail.find(hop.peer_id) == std::string::npos) {
      detail += " (hop=" + hop.peer_id + ")";
    }
    walk->result.failures.push_back(detail);
    log().warning << "SoftMigrate hop failed: " << detail;
    Next([this, walk, index]() { Try(walk, index + 1); });
    return;
  }
  walk->result.picked = hop;
  walk->done(std::move(walk->result));
}

void LiveHopPick::Next(std::function<void()> step) {
  outbox_.Emit(live_hop_pick_event::Continue{steps_.Store(std::move(step))});
}

} // namespace pp::live
