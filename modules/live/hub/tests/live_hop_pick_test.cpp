// calls-through-live C2: a session's hop pick (LiveHopPick) — the device's relays (live's ranking) ordered for a
// product's ask, then walked in order: a hop not dialable skipped, one reached by circuit first, the product's attach asked of each until one holds,
// and a walk the relay path left behind stopped without a verdict. Passive: what it gives back comes as its events
// through the outbox a test plays here.
#include "live/hub/LiveHopPick.h"
#include "live/testing/LiveManualClock.h"
#include "live/hub/LiveHopPlan.h"
#include "live/hub/LiveHopPlanning.h"
#include "live/hub/LiveHopRanking.h"
#include "live/hub/LiveHopRelayDeps.h"
#include "live/hub/LiveRelayPath.h"
#include "live/testing/FakeLivePolicy.h"
#include "live/testing/FakeLiveSignals.h"
#include "live/testing/FakeParticipantsOwner.h"
#include "live/testing/FakeSessionEngine.h"

#include "core/people/IContactBook.h"

#include <gtest/gtest.h>

#include <algorithm>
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
    if (no_address.count(peer) > 0) {
      return std::nullopt;
    }
    return "/ip4/198.51.100.7/udp/4001/quic-v1/p2p/" + peer;
  }
  void ClearDialBackoff(const std::string& /*peer*/) override {}
  void AbortInflightDial(const std::string& /*peer*/) override {}
  void ClearPeerCircuitHop(const std::string& /*peer*/) override {}

  std::set<std::string> dialable;
  std::set<std::string> no_address;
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

const std::vector<std::string> kPeers = {"12D3KooWCmqCKgBL47m25WzUgiAPayf3GqKiRosmPvAqp2MQUFYR",
                                         "12D3KooW9xCm2jWjNVrwh51SWCQBMYdMyeU3NpT85QhLVkF6PcNM",
                                         "12D3KooWDpJ7As7BWAwRMfu1VU2WCqNjvq387JEYKDBj4kx6nXTN"};

std::string SeedAddr(const std::string& peer) {
  return "/ip4/203.0.113." + std::to_string(1 + (peer.back() % 50)) + "/udp/4001/quic-v1/p2p/" + peer;
}

/** A relay path with its lent parts and a pick on it; the pick's events are kept for the test to hand back. */
struct Rig {
  explicit Rig(std::vector<std::string> seeds = kPeers)
      : channel("session:1", "frames|session:1", handle, nullptr, clock) {
    deps.dial = &dial;
    deps.circuit_reach = &reach;
    deps.prefer_contacts = false;
    deps.effective_seeds = [seeds]() {
      std::vector<mesh::MeshSeed> out;
      for (const std::string& peer : seeds) {
        out.push_back({peer, SeedAddr(peer), mesh::MeshSeedOrigin::Configured, true});
      }
      return out;
    };
    ranking.SetMediaRelayDeps(&deps);
    OwnerOutbox<LiveHopPickEvent>::Sink sink;
    sink.emit = [this](LiveHopPickEvent event) { events.push_back(std::move(event)); };
    pick.SetOutbox(OwnerOutbox<LiveHopPickEvent>(std::move(sink)));
  }

  /** The device's relays as a wide-scope pick orders them, with nothing named or planned. */
  std::vector<std::string> Base() const {
    std::vector<std::string> out;
    for (const mesh::MeshHopCandidate& hop :
         SelectMediaHop(ranking.Ranked(), LiveHopScope::Wide, "", false, "", false)) {
      out.push_back(hop.peer_id);
    }
    return out;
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
    hooks.walking = [this]() { ++walking; };
    hooks.trying = [this](const LiveHopTry& hop) { tried.push_back(hop.peer_id); };
    hooks.attach = [this](const LiveHopTry& hop, std::function<void(Roe<void>)> done) {
      attached.push_back(hop);
      done(failing.count(hop.peer_id) > 0 ? Roe<void>(Error("attach refused")) : Roe<void>());
    };
    return hooks;
  }

  /** Walk `ask` with every hop dialable and every attach refused: the order the pick tries them in. */
  std::vector<std::string> Order(const LiveHopAsk& ask) {
    deps.circuit_reach = nullptr;
    attached.clear();
    for (const std::string& peer : kPeers) {
      dial.dialable.insert(peer);
      failing.insert(peer);
    }
    dial.dialable.insert("peerP");
    failing.insert("peerP");
    pick.Walk(ask, Hooks(), [](LiveHopPick::Result) {});
    Drain();
    std::vector<std::string> out;
    for (const LiveHopTry& hop : attached) {
      out.push_back(hop.peer_id);
    }
    return out;
  }

  FakeLivePolicy policy;
  live_testing::LiveManualClock clock{1'000};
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
  LiveHopPick pick{deps, ranking, path};

  std::vector<LiveHopPickEvent> events;
  std::set<std::string> failing;
  int walking = 0;
  std::vector<std::string> tried;
  std::vector<LiveHopTry> attached;
};

TEST(LiveHopPickTest, TheRankingsOrderThenTheNamedOrPlannedHopFirst) {
  Rig rig;
  const std::vector<std::string> base = rig.Base();
  ASSERT_EQ(base.size(), 3U) << "the device's three seeds are its relays";
  LiveHopAsk ask;
  ask.session_id = "session:1";
  EXPECT_EQ(rig.Order(ask), base);

  ask.planned_hop = LivePlannedHop{base[2], ""};
  EXPECT_EQ(rig.Order(ask), (std::vector<std::string>{base[2], base[0], base[1]})) << "the invite's plan first";

  ask.prefer_hop = base[1];
  EXPECT_EQ(rig.Order(ask), (std::vector<std::string>{base[1], base[0], base[2]}))
      << "a re-pick's named hop beats the invite's plan";

  ask.prefer_hop.clear();
  ask.planned_hop = LivePlannedHop{"peerP", "/ip4/203.0.113.9/udp/4001/quic-v1/p2p/peerP"};
  EXPECT_EQ(rig.Order(ask), (std::vector<std::string>{"peerP", base[0], base[1], base[2]}))
      << "a planned hop not among the relays joins them first, by its address";

  ask.planned_hop.reset();
  ask.avoid_hop = base[0];
  EXPECT_EQ(rig.Order(ask), (std::vector<std::string>{base[1], base[2]})) << "a relay just lost is not tried";
}

TEST(LiveHopPickTest, AHopNotDialableIsSkippedAndAFailedAttachTriesTheNext) {
  Rig rig;
  const std::vector<std::string> base = rig.Base();
  ASSERT_EQ(base.size(), 3U);
  rig.deps.circuit_reach = nullptr; // no reach: a hop not dialable is skipped at once
  rig.dial.dialable = {base[1], base[2]};
  rig.failing = {base[1]};
  std::optional<LiveHopPick::Result> result;
  LiveHopAsk ask;
  ask.session_id = "session:1";
  rig.pick.Walk(ask, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  EXPECT_FALSE(result) << "a failed attach goes on as the pick's next event, not inside the attach's answer";
  rig.Drain();

  ASSERT_TRUE(result);
  ASSERT_TRUE(result->picked);
  EXPECT_EQ(result->picked->peer_id, base[2]);
  EXPECT_EQ(result->picked->multiaddr, SeedAddr(base[2]));
  EXPECT_FALSE(result->stale);
  ASSERT_EQ(result->failures.size(), 2U);
  EXPECT_EQ(result->failures[0], "hop not dialable (hop=" + base[0] + ")");
  EXPECT_EQ(result->failures[1], "attach refused (hop=" + base[1] + ")");
  EXPECT_EQ(rig.walking, 1);
  EXPECT_EQ(rig.tried, (std::vector<std::string>{base[1], base[2]})) << "the product hears each hop it attaches to";
  EXPECT_EQ(rig.path.AttachingRelay(), base[2]);
  EXPECT_EQ(rig.dial.registered, (std::vector<std::string>{base[0] + " " + SeedAddr(base[0])}))
      << "only a hop not dialable has its published address registered";
}

TEST(LiveHopPickTest, AHopNotDialableIsReachedByCircuitFirst) {
  Rig rig({kPeers[0]});
  std::optional<LiveHopPick::Result> result;
  LiveHopAsk ask;
  ask.session_id = "session:1";
  rig.pick.Walk(ask, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  EXPECT_EQ(rig.dial.registered, (std::vector<std::string>{kPeers[0] + " " + SeedAddr(kPeers[0])}))
      << "a seed's published address is registered before the dial";
  EXPECT_EQ(rig.reach.asked, (std::vector<std::string>{kPeers[0]}));
  EXPECT_TRUE(rig.attached.empty()) << "no attach before the reach answers";

  ASSERT_TRUE(rig.reach.answer);
  rig.reach.answer();
  EXPECT_TRUE(rig.attached.empty()) << "the reach only reports: the pick goes on as its next event";
  rig.Drain();
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->picked);
  EXPECT_EQ(result->picked->peer_id, kPeers[0]);
  EXPECT_TRUE(result->failures.empty());
}

TEST(LiveHopPickTest, AWalkThePathLeftBehindStopsWithoutAVerdict) {
  Rig rig;
  const std::vector<std::string> base = rig.Base();
  ASSERT_EQ(base.size(), 3U);
  rig.deps.circuit_reach = nullptr;
  rig.dial.dialable = {base[0], base[1], base[2]};
  rig.failing = {base[0]};
  std::optional<LiveHopPick::Result> result;
  LiveHopAsk ask;
  ask.session_id = "session:1";
  ask.expected_gen = rig.path.ClaimFlight();
  rig.pick.Walk(ask, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  (void)rig.path.ClaimFlight(); // a newer flight: the walk's generation is gone
  rig.Drain();

  ASSERT_TRUE(result);
  EXPECT_TRUE(result->stale);
  EXPECT_FALSE(result->picked);
  ASSERT_EQ(rig.attached.size(), 1U) << "the next hop is not tried for a path that moved on";
  EXPECT_EQ(rig.attached[0].peer_id, base[0]);
}

TEST(LiveHopPickTest, NoRelayEndsAtOnceWithNoFailures) {
  Rig rig({});
  std::optional<LiveHopPick::Result> result;
  rig.pick.Walk(LiveHopAsk{}, rig.Hooks(), [&](LiveHopPick::Result r) { result = std::move(r); });
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->picked);
  EXPECT_FALSE(result->stale);
  EXPECT_TRUE(result->failures.empty());
  EXPECT_EQ(rig.walking, 0) << "the product's words for a walk are not said when there is none";
}

// What a product asks of the hops besides a pick, in peer ids (calls-through-live CT002).
TEST(LiveHopRankingTest, SaysWhichHopsCanBeReachedByPeerId) {
  Rig rig;
  const std::vector<std::string> base = rig.Base();
  ASSERT_EQ(base.size(), 3U);
  rig.dial.dialable = {base[0]};
  const std::vector<std::string> dialable = rig.ranking.DialableHopIds();
  EXPECT_NE(std::find(dialable.begin(), dialable.end(), base[0]), dialable.end());
  EXPECT_TRUE(rig.ranking.CanReach(base[1])) << "not dialled yet, but it has an address";
  EXPECT_FALSE(rig.ranking.CanReach(""));
  EXPECT_FALSE(rig.ranking.OnOurLan(base[0])) << "nobody said so";
  rig.deps.peer_lan_confirmed = [&](const std::string& peer) { return peer == base[0]; };
  EXPECT_TRUE(rig.ranking.OnOurLan(base[0]));
  EXPECT_FALSE(rig.ranking.OnOurLan(base[1]));

  LiveHopRanking unbound(rig.contacts); // before the mesh is up
  EXPECT_TRUE(unbound.DialableHopIds().empty());
  EXPECT_FALSE(unbound.CanReach(base[0]));
  EXPECT_FALSE(unbound.OnOurLan(base[0]));

  EXPECT_TRUE(IsPrivateHopMa("/ip4/192.168.1.4/udp/1/adp/2"));
  EXPECT_FALSE(IsPrivateHopMa("/ip4/203.0.113.4/udp/1/adp/2"));
  EXPECT_FALSE(IsPrivateHopMa(""));
}

// V050 at the third join: a relay this device cannot dial is no adjustment, whoever else reached it. The pick would skip
// it and could end on the planned one, which someone in the call refused.
TEST(LiveHopPlanningTest, TheAdjustmentIsARelayThisDeviceCanDial) {
  const std::string planned = kPeers[0];
  const std::string other = kPeers[1];
  Rig rig({planned});
  rig.dial.no_address.insert(other);
  rig.deps.list_media_relay_peers = [other]() { return std::vector<std::string>{other}; };
  const auto ranked = rig.ranking.Ranked();
  ASSERT_TRUE(std::any_of(ranked.begin(), ranked.end(), [&](const auto& hop) { return hop.peer_id == other; }))
      << "ranked, and with no way to dial it";

  LiveHopPlanning planning([planned](const LiveSessionId&) { return LivePlannedHop{planned, SeedAddr(planned)}; },
                           rig.ranking);
  planning.SetMediaRelayDeps(&rig.deps);
  const auto refused = [&](std::vector<std::string> reached) {
    LiveHopReport report;
    report.planned_hop_ok = false;
    report.unreachable_hops = {planned};
    report.reachable_hops = std::move(reached);
    return report;
  };
  using Action = LiveHopPlanning::JoinOutcome::Action;
  planning.NoteAcceptReport("call:1", "b", refused({}));
  LiveHopReport reached;
  reached.planned_hop_ok = true;
  reached.reachable_hops = {planned, other};
  planning.NoteAcceptReport("call:1", "c", reached);
  EXPECT_EQ(planning.ResolveAtJoin("call:1", "c", {"b", "c"}).action, Action::RefuseJoiner) << "c alone reached it";
  planning.NoteAcceptReport("call:1", "b", refused({other}));
  EXPECT_EQ(planning.ResolveAtJoin("call:1", "c", {"b", "c"}).action, Action::RefuseJoiner) << "everyone else did";

  rig.dial.dialable.insert(other);
  const auto outcome = planning.ResolveAtJoin("call:1", "c", {"b", "c"});
  EXPECT_EQ(outcome.action, Action::Proceed);
  ASSERT_TRUE(outcome.adjusted_plan);
  EXPECT_EQ(outcome.adjusted_plan->peer_id, other);
}

/** A planner on its own: what members said of their relays, and where the group may move for one of them. */
struct MoveRig {
  Rig rig;
  LiveHopPlanning planning{[](const LiveSessionId&) { return std::optional<LivePlannedHop>{}; }, rig.ranking};
  std::string group_on = "X";

  std::vector<std::string> For(const std::string& guest, const std::vector<std::string>& others,
                               const std::vector<std::string>& hops = {"X", "Y", "Z"}) const {
    return planning.UsableForMove("call:1", guest, others, hops,
                                  [this](const std::string& hop) { return hop == group_on; });
  }
};

using HopList = std::vector<std::string>;

// A hop someone failed on is out for as long as they are in the call: each failure takes one away, so the moves end.
TEST(LiveHopPlanningTest, AFailedAttachRulesTheHopOutWhileTheMemberIsInTheCall) {
  MoveRig on;
  on.planning.NoteAttachFailed("call:1", "d", "X");
  EXPECT_EQ(on.For("d", {"b", "c"}), (HopList{"Y", "Z"})) << "not back to it for d itself";
  on.group_on = "Y";
  on.planning.NoteAttachFailed("call:1", "b", "Y");
  EXPECT_EQ(on.For("b", {"c", "d"}), HopList{"Z"}) << "nor to d's X";
  on.planning.NoteAttachFailed("call:1", "c", "Z");
  EXPECT_TRUE(on.For("b", {"c", "d"}).empty());
  EXPECT_EQ(on.For("b", {"c"}), HopList{"X"}) << "d left, or was refused: its word limits nobody";
  EXPECT_EQ(on.For("b", {}), (HopList{"X", "Z"})) << "alone with the owner";
  EXPECT_EQ(LiveHopPlanning([](const LiveSessionId&) { return std::optional<LivePlannedHop>{}; }, on.rig.ranking)
                .UsableForMove("call:1", "b", {"c", "d"}, {"X"}, [](const std::string&) { return false; }),
            HopList{"X"})
      << "nothing noted: unknown stays";

  on.planning.NoteAcceptReport("call:1", "d", {});
  EXPECT_TRUE(on.For("b", {"c", "d"}).empty()) << "d's accept again: no new stay";
  on.planning.NoteNewStay("call:1", "d");
  EXPECT_EQ(on.For("b", {"c", "d"}), HopList{"X"}) << "d left and came back: its earlier failure is forgotten";
  on.planning.Forget("call:1");
  EXPECT_EQ(on.For("b", {"c", "d"}), (HopList{"X", "Y", "Z"})) << "the call's media is over";
}

// A report about the hop the group has left comes late: the member is told where the group is, though someone else has
// failed there. No one moves for that.
TEST(LiveHopPlanningTest, TheHopTheGroupIsOnNeedsNoMove) {
  MoveRig on;
  on.group_on = "Y";
  on.planning.NoteAttachFailed("call:1", "d", "X");
  on.planning.NoteAttachFailed("call:1", "b", "Y");
  EXPECT_EQ(on.For("d", {"b", "c"}, {"Y"}), HopList{"Y"});
  on.planning.NoteAttachFailed("call:1", "d", "Y");
  EXPECT_TRUE(on.For("d", {"b", "c"}, {"Y"}).empty()) << "d failed there itself";
}

TEST(LiveHopPlanningTest, AMemberThatNamesTooManyFailuresIsMovedForNoMore) {
  MoveRig on;
  for (int i = 0; i < 15; ++i) {
    on.planning.NoteAttachFailed("call:1", "d", "hop:" + std::to_string(i));
  }
  EXPECT_EQ(on.For("d", {"b"}), (HopList{"X", "Y", "Z"}));
  on.planning.NoteAttachFailed("call:1", "d", "hop:15");
  EXPECT_TRUE(on.For("d", {"b"}).empty());
}

} // namespace
} // namespace pp::live
