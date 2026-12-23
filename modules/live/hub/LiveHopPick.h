#pragma once

#include "live/LiveHopTypes.h"
#include "live/LiveIds.h"
#include "live/hub/ILivePolicy.h"

#include "common/Error.h"
#include "common/Module.h"
#include "common/runtime/OwnerOutbox.h"
#include "common/runtime/OwnerSteps.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {

struct LiveHopRelayDeps;
class LiveHopRanking;
class LiveRelayPath;

/** One hop the pick tries: whose relay, where (empty: by circuit), and whether it is this device's own. */
struct LiveHopTry {
  std::string peer_id;
  std::string multiaddr;
  bool self_hop = false;
};

/**
 * What a product asks the pick for (calls-through-live CT001: the hop choice is live's). The session's other members
 * judge the hop's scope and whether their LAN is confirmed; a named hop (a re-pick) goes first, else the planned hop
 * its invite carried. `expected_gen`: the relay path's generation the ask was made in (0: any).
 */
struct LiveHopAsk {
  LiveSessionId session_id;
  std::vector<std::string> peer_identities;
  std::string prefer_hop;
  std::optional<LivePlannedHop> planned_hop;
  uint64_t expected_gen = 0;
};

/** The pick's own events: a stored step's turn (the circuit reach answered, or the next hop after a failed one). */
namespace live_hop_pick_event {
struct Continue {
  uint64_t id = 0;
};
} // namespace live_hop_pick_event

using LiveHopPickEvent = std::variant<live_hop_pick_event::Continue>;

/**
 * A session's hop pick (calls-through-live C2, the hop service's pick half): ranks the relays a session may use for
 * its peers and walks them in order — registers a hop's address, reaches it by circuit when it is not dialable yet,
 * skips one another dial holds, and asks the product to attach to each until one holds. The product says who picks
 * and when, its words while a pick runs, and what an attached hop means to its members; live says which hop.
 *
 * Passive (live-sessions LS006): what answers on another thread comes back as a `LiveHopPickEvent` through the outbox
 * its owner lends, and the owner hands it to `Handle`. One per relay path; owner only (`kMediaSessionsOwner`).
 */
class LiveHopPick : public Module {
public:
  /** The product's attach to one hop: its seat notice and take; `done` once it holds or failed. */
  using AttachFn = std::function<void(const LiveHopTry& hop, std::function<void(Roe<void>)> done)>;

  struct Hooks {
    AttachFn attach;
    /** Optional: just before each attach (the product's words, a self hop's record). */
    std::function<void(const LiveHopTry& hop)> trying;
  };

  /**
   * How a walk ended: the hop that holds, or none with each tried hop's failure (empty: there was none to try).
   * `stale`: the relay path moved to another generation meanwhile, so the walk stopped without a verdict.
   */
  struct Result {
    std::optional<LiveHopTry> picked;
    std::vector<std::string> failures;
    bool stale = false;
  };
  using Done = std::function<void(Result)>;

  LiveHopPick(const LiveHopRelayDeps& deps, const LiveHopRanking& ranking, const ILivePolicy& policy,
              LiveRelayPath& path);

  void SetOutbox(OwnerOutbox<LiveHopPickEvent> outbox) { outbox_ = std::move(outbox); }

  /** This device's peer id on its relay client (empty when it has none). */
  std::string LocalPeerId() const;

  /** The relays for `ask`, best first: the policy's candidates ranked for the peers' scope, then the named hop or the
   * planned one first. */
  std::vector<LiveRelayCandidate> Rank(const LiveHopAsk& ask) const;

  /** Walk `ranked` in order; `done` once a hop holds, all failed, or the path moved on. */
  void Walk(const LiveHopAsk& ask, std::vector<LiveRelayCandidate> ranked, Hooks hooks, Done done);

  void Handle(LiveHopPickEvent& event);

private:
  struct Walking;
  void Try(std::shared_ptr<Walking> walk, size_t index);
  void Attach(std::shared_ptr<Walking> walk, size_t index);
  void OnAttached(const std::shared_ptr<Walking>& walk, size_t index, const LiveHopTry& hop, Roe<void> attached);
  /** `step` as the pick's next event, never inside the flow that reported it. */
  void Next(std::function<void()> step);

  const LiveHopRelayDeps& deps_;
  const LiveHopRanking& ranking_;
  const ILivePolicy& policy_;
  LiveRelayPath& path_;
  OwnerOutbox<LiveHopPickEvent> outbox_;
  OwnerSteps steps_;
};

} // namespace pp::live
