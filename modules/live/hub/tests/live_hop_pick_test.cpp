// calls-through-live C2: a session's hop pick (LiveHopPick) — the relays ranked for a product's ask, then walked in
// order: a hop not dialable skipped, one reached by circuit first, the product's attach asked of each until one holds,
// and a walk the relay path left behind stopped without a verdict. Passive: what it gives back comes as its events
// through the outbox a test plays here.
#include "live/hub/LiveHopPick.h"
#include "live/hub/LiveHopRanking.h"
#include "live/hub/LiveHopRelayDeps.h"
#include "live/hub/LiveRelayPath.h"
#include "live/testing/FakeLivePolicy.h"
#include "live/testing/FakeLiveSignals.h"
#include "live/testing/FakeParticipantsOwner.h"
#include "live/testing/FakeSessionEngine.h"

#include "core/people/IContactBook.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

using live_testing::FakeLivePolicy;
using live_testing::FakeLiveSignals;

class NoContacts final : public IContactBook {
public:
  Roe<std::vector<Contact>> List() const override { return std::vector<Contact>{}; }
  Roe<std::optional<Contact>> FindByIdentity(const std::string& /*identity*/,
                                             std::optional<mesh::ContactIdKind> /*kind*/) const override {
    return std::optional<Contact>{};
  }
  Roe<Contact> Upsert(const Contact& /*contact*/) override { return Error("read only"); }
};

/** A dial registry whose dialable peers the test says; a registered address makes nothing dialable. */
class Dial final : public mesh::IDialRegistry {
public:
  Roe<void> RegisterEndpoint(const std::string& peer, const std::string& ma) override {
    registered.push_back(peer + " " + ma);
    return {};
  }
  bool IsDialable(const std::string& peer) const override { return dialable.count(peer) > 0; }
  std::optional<std::string> PreferredMultiaddr(const std::string& peer) const override {
    return "/ip4/198.51.100.7/udp/4001/quic-v1/p2p/" + peer;
  }
  void ClearDialBackoff(const std::string& /*peer*/) override {}
  void AbortInflightDial(const std::string& /*peer*/) override {}
  void ClearPeerCircuitHop(const std::string& /*peer*/) override {}

  std::set<std::string> dialable;
  std::vector<std::string> registered;
};

/** A circuit reach that answers when the test says (as from another thread): the hop is dialable after it. */
class Reach final : public mesh::ICircuitHopReach {
public:
  explicit Reach(Dial& dial) : dial_(dial) {}
  mesh::CircuitReachRoe TryEnsureHopReachable(const std::string& /*hop*/) override { return {}; }
  mesh::CircuitReachRoe TryEnsurePeerReachable(const std::string& /*peer*/) override { return {}; }
  void TryEnsureHopReachableAsync(const std::string& hop, mesh::CircuitReachDone on_done) override {
    asked.push_back(hop);
    answer = [this, hop, on_done = std::move(on_done)]() {
      dial_.dialable.insert(hop);
      on_done({});
    };
  }

  std::vector<std::string> asked;
  std::function<void()> answer;

private:
  Dial& dial_;
};

LiveRelayCandidate Hop(const std::string& peer, const std::string& ma = {}) {
  LiveRelayCandidate hop;
  hop.peer_id = peer;
  hop.multiaddr = ma;
  return hop;
}

std::vector<std::string> Peers(const std::vector<LiveRelayCandidate>& hops) {
  std::vector<std::string> out;
  for (const LiveRelayCandidate& hop : hops) {
    out.push_back(hop.peer_id);
  }
  return out;
}

/** A relay path with its lent parts and a pick on it; the pick's events are kept for the test to hand back. */
struct Rig {
  Rig() : channel("session:1", "frames|session:1", handle, nullptr, clock) {
    deps.dial = &dial;
    deps.circuit_reach = &reach;
    OwnerOutbox<LiveHopPickEvent>::Sink sink;
    sink.emit = [this](LiveHopPickEvent event) { events.push_back(std::move(event)); };
    pick.SetOutbox(OwnerOutbox<LiveHopPickEvent>(std::move(sink)));
  }

  /** Hand the pick its events, as its owner does, until none is left. */
  void Drain() {
    while (!events.empty()) {
      LiveHopPickEvent event = std::move(events.front());
      events.erase(events.begin());
      pick.Handle(event);
    }
  }

  LiveHopPick::Hooks Hooks() {
    LiveHopPick::Hooks hooks;
    hooks.trying = [this](const LiveHopTry& hop) { tried.push_back(hop.peer_id); };
    hooks.attach = [this](const LiveHopTry& hop, std::function<void(Roe<void>)> done) {
      attached.push_back(hop);
      done(failing.count(hop.peer_id) > 0 ? Roe<void>(Error("attach refused")) : Roe<void>());
    };
    return hooks;
  }

  FakeLivePolicy policy;
  pp::adp::VirtualClock clock{1'000};
  FakeLiveSignals signals;
  live_testing::FakeSessionEngine engine;
  std::shared_ptr<LiveEngineHandle> handle = std::make_shared<LiveEngineHandle>("session:1", engine);
  LiveFrameChannel channel;
  LiveRelaySeat seat{[]() { return mesh::MediaRelayAttachPorts{}; }};
  live_testing::FakeParticipantsOwner participants;
  ParticipantLivenessWatch liveness{LiveLivenessWindows{}};
  std::shared_ptr<LiveKeyRing> keys = std::make_shared<LiveKeyRing>();
  LiveRelayPath path{"session:1", channel, seat, *handle, keys, participants, liveness, signals, policy, clock};
  NoContacts contacts;
  LiveHopRanking ranking{contacts};
  Dial dial;
  Reach reach{dial};
  LiveHopRelayDeps deps;
  LiveHopPick pick{deps, ranking, policy, path};

  std::vector<LiveHopPickEvent> events;
  std::set<std::string> failing;
  std::vector<std::string> tried;
  std::vector<LiveHopTry> attached;
};

TEST(LiveHopPickTest, TheNamedHopGoesFirstElseThePlannedOne) {
  Rig rig;
  rig.policy.relay_candidates = {Hop("peerA"), Hop("peerB"), Hop("peerC")};
  LiveHopAsk ask;
  ask.session_id = "session:1";
  ask.planned_hop = LivePlannedHop{"peerC", ""};
  EXPECT_EQ(Peers(rig.pick.Rank(ask)), (std::vector<std::string>{"peerC", "peerA", "peerB"}));

  ask.prefer_hop = "peerB";
  EXPECT_EQ(Peers(rig.pick.Rank(ask)), (std::vector<std::string>{"peerB", "peerA", "peerC"}))
      << "a re-pick's named hop beats the invite's plan";

  ask.prefer_hop.clear();
  ask.planned_hop = LivePlannedHop{"peerP", "/ip4/203.0.113.9/udp/4001/quic-v1/p2p/peerP"};
  EXPECT_EQ(Peers(rig.pick.Rank(ask)), (std::vector<std::string>{"peerP", "peerA", "peerB", "peerC"}))
      << "a planned hop not among the candidates joins them first, by its address";
}

TEST(LiveHopPickTest, AHopNotDialableIsSkippedAndAFailedAttachTriesTheNext) {
  Rig rig;
  rig.deps.circuit_reach = nullptr; // no reach: a hop not dialable is skipped at once
  rig.dial.dialable = {"peerB", "peerC"};
  rig.failing = {"peerB"};
  std::optional<LiveHopPick::Result> result;
  LiveHopAsk ask;
  ask.session_id = "session:1";
  rig.pick.Walk(ask, {Hop("peerA"), Hop("peerB", "/ip4/203.0.113.2/udp/4001/quic-v1/p2p/peerB"), Hop("peerC")},
                rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  EXPECT_FALSE(result) << "a failed attach goes on as the pick's next event, not inside the attach's answer";
  rig.Drain();

  ASSERT_TRUE(result);
  ASSERT_TRUE(result->picked);
  EXPECT_EQ(result->picked->peer_id, "peerC");
  EXPECT_EQ(result->picked->multiaddr, "/ip4/198.51.100.7/udp/4001/quic-v1/p2p/peerC")
      << "a hop with no address of its own takes the dial registry's";
  EXPECT_FALSE(result->stale);
  ASSERT_EQ(result->failures.size(), 2U);
  EXPECT_EQ(result->failures[0], "hop not dialable (hop=peerA)");
  EXPECT_EQ(result->failures[1], "attach refused (hop=peerB)");
  EXPECT_EQ(rig.tried, (std::vector<std::string>{"peerB", "peerC"})) << "the product hears each hop it attaches to";
  EXPECT_EQ(rig.path.AttachingRelay(), "peerC");
  EXPECT_EQ(rig.dial.registered, (std::vector<std::string>{})) << "a dialable hop's address is not registered again";
}

TEST(LiveHopPickTest, AHopNotDialableIsReachedByCircuitFirst) {
  Rig rig;
  std::optional<LiveHopPick::Result> result;
  LiveHopAsk ask;
  ask.session_id = "session:1";
  rig.pick.Walk(ask, {Hop("peerA", "/ip4/203.0.113.1/udp/4001/quic-v1/p2p/peerA")}, rig.Hooks(),
                [&](LiveHopPick::Result r) { result = std::move(r); });
  EXPECT_EQ(rig.dial.registered, (std::vector<std::string>{"peerA /ip4/203.0.113.1/udp/4001/quic-v1/p2p/peerA"}))
      << "a seed's published address is registered before the dial";
  EXPECT_EQ(rig.reach.asked, (std::vector<std::string>{"peerA"}));
  EXPECT_TRUE(rig.attached.empty()) << "no attach before the reach answers";

  ASSERT_TRUE(rig.reach.answer);
  rig.reach.answer();
  EXPECT_TRUE(rig.attached.empty()) << "the reach only reports: the pick goes on as its next event";
  rig.Drain();
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->picked);
  EXPECT_EQ(result->picked->peer_id, "peerA");
  EXPECT_TRUE(result->failures.empty());
}

TEST(LiveHopPickTest, AWalkThePathLeftBehindStopsWithoutAVerdict) {
  Rig rig;
  rig.deps.circuit_reach = nullptr;
  rig.dial.dialable = {"peerA", "peerB"};
  rig.failing = {"peerA"};
  std::optional<LiveHopPick::Result> result;
  LiveHopAsk ask;
  ask.session_id = "session:1";
  ask.expected_gen = rig.path.ClaimFlight();
  rig.pick.Walk(ask, {Hop("peerA"), Hop("peerB")}, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  (void)rig.path.ClaimFlight(); // a newer flight: the walk's generation is gone
  rig.Drain();

  ASSERT_TRUE(result);
  EXPECT_TRUE(result->stale);
  EXPECT_FALSE(result->picked);
  ASSERT_EQ(rig.attached.size(), 1U) << "the next hop is not tried for a path that moved on";
  EXPECT_EQ(rig.attached[0].peer_id, "peerA");
}

TEST(LiveHopPickTest, NothingRankedEndsWithNoFailures) {
  Rig rig;
  std::optional<LiveHopPick::Result> result;
  rig.pick.Walk(LiveHopAsk{}, {}, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->picked);
  EXPECT_FALSE(result->stale);
  EXPECT_TRUE(result->failures.empty());
}

} // namespace
} // namespace pp::live
