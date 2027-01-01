#include "peer_rpc/PeerRpc.h"

#include "peer_rpc/PeerPort.h"
#include "mesh/testing/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "peer_rpc/types/Names.h"

namespace pp::peer_rpc {
namespace {

using std::chrono::milliseconds;

constexpr const char* kProtocol = "/pp/test/peer-rpc/1.0.0";

std::vector<uint8_t> Bytes(const std::string& text) {
  return {text.begin(), text.end()};
}

std::string Text(const std::vector<uint8_t>& bytes) {
  return {bytes.begin(), bytes.end()};
}

/** Two linked-to-be nodes, A asking and B serving, each with its port of the test protocol. */
struct Pair {
  std::unique_ptr<mesh::test::AmpMeshHarness> h;
  std::unique_ptr<PeerPorts> ports_a;
  std::unique_ptr<PeerPorts> ports_b;
  std::shared_ptr<PeerPort> a;
  std::shared_ptr<PeerPort> b;

  static std::unique_ptr<Pair> Make() {
    EXPECT_GE(sodium_init(), 0);
    auto created = mesh::test::AmpMeshHarness::Create();
    EXPECT_TRUE(static_cast<bool>(created));
    auto pair = std::make_unique<Pair>();
    pair->h = std::move(*created);
    EXPECT_TRUE(static_cast<bool>(pair->h->runtime_a->RegisterEndpoint(pair->h->peer_id_b, pair->h->ma_b)));
    EXPECT_TRUE(static_cast<bool>(pair->h->runtime_b->RegisterEndpoint(pair->h->peer_id_a, pair->h->ma_a)));
    pair->ports_a = AmpPeerPorts(*pair->h->runtime_a);
    pair->ports_b = AmpPeerPorts(*pair->h->runtime_b);
    const pp::amp::ChannelPolicy open = pp::amp::ControlJsonChannelPolicy();
    pair->a = pair->ports_a->Port(kProtocol, open);
    pair->b = pair->ports_b->Port(kProtocol, open);
    return pair;
  }

  PeerRpcRequest To(const std::string& request, milliseconds timeout = milliseconds(4000)) const {
    return PeerRpcRequest{
        .peer_id = h->peer_id_b, .reach = PeerReach::Full, .frames = {Bytes(request)}, .timeout = timeout};
  }

  /** Pump both nodes until `done` (bounded). */
  void PumpUntil(const std::function<bool()>& done, milliseconds limit = milliseconds(8000)) const {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!done() && std::chrono::steady_clock::now() < deadline) {
      h->PumpBoth();
      std::this_thread::sleep_for(milliseconds(1));
    }
  }
};

PeerRpcServer::Options Serving(PeerRpcServer::Handler handler) {
  return PeerRpcServer::Options{.inbound_policy = amp::InboundReplyPolicy(pp::amp::ControlJsonChannelPolicy()),
                                .handler = std::move(handler)};
}

/** One answer, collected from whichever thread gives it. */
struct Answer {
  std::mutex mu;
  std::optional<PeerRpcRoe> got;

  std::function<void(PeerRpcRoe)> Sink() {
    return [this](PeerRpcRoe value) {
      std::lock_guard lock(mu);
      got = std::move(value);
    };
  }
  bool Has() {
    std::lock_guard lock(mu);
    return got.has_value();
  }
};

TEST(PeerRpcTest, OneRequestOneAnswerNamingTheAskingPeer) {
  auto pair = Pair::Make();
  std::string asked_by;
  PeerRpcServer server(Serving(
      [&](std::vector<std::vector<uint8_t>> frames, const std::string& remote, std::shared_ptr<PeerRpcReply> reply) {
        asked_by = remote;
        ASSERT_EQ(frames.size(), 1u);
        reply->Send(Bytes("echo:" + Text(frames[0])));
      }));
  ASSERT_TRUE(server.Attach(pair->b));

  Answer answer;
  AskPeer(pair->a, pair->To("ping"), answer.Sink());
  pair->PumpUntil([&] { return answer.Has(); });
  ASSERT_TRUE(answer.got.has_value());
  ASSERT_TRUE(*answer.got) << answer.got->error().message;
  EXPECT_EQ(Text(answer.got->value()), "echo:ping");
  EXPECT_EQ(asked_by, pair->h->peer_id_a) << "the server sees the link's authenticated PeerId";
}

// A blob push is its request, then its bytes: the server hands the handler the whole request.
TEST(PeerRpcTest, ARequestOfSeveralFramesIsHandedWhole) {
  auto pair = Pair::Make();
  PeerRpcServer::Options options =
      Serving([](std::vector<std::vector<uint8_t>> frames, const std::string&, std::shared_ptr<PeerRpcReply> reply) {
        std::string joined;
        for (const auto& frame : frames) {
          joined += Text(frame) + "|";
        }
        reply->Send(Bytes(joined));
      });
  options.frame_count = [](const std::vector<uint8_t>& first) { return Text(first) == "push" ? 2u : 1u; };
  PeerRpcServer server(std::move(options));
  ASSERT_TRUE(server.Attach(pair->b));

  Answer two;
  PeerRpcRequest push = pair->To("push");
  push.frames.push_back(Bytes("bytes"));
  AskPeer(pair->a, std::move(push), two.Sink());
  pair->PumpUntil([&] { return two.Has(); });
  ASSERT_TRUE(two.got.has_value() && *two.got) << (two.got ? two.got->error().message : "no answer");
  EXPECT_EQ(Text(two.got->value()), "push|bytes|");

  Answer one;
  AskPeer(pair->a, pair->To("fetch"), one.Sink());
  pair->PumpUntil([&] { return one.Has(); });
  ASSERT_TRUE(one.got.has_value() && *one.got);
  EXPECT_EQ(Text(one.got->value()), "fetch|");
}

// A server that answers nothing (a malformed request, a refusal it does not explain) ends the channel; the asker knows
// then, not at its deadline.
TEST(PeerRpcTest, NoReplyEndsTheChannelAndTheAskerKnowsBeforeItsDeadline) {
  auto pair = Pair::Make();
  PeerRpcServer server(Serving([](std::vector<std::vector<uint8_t>>, const std::string&,
                                  std::shared_ptr<PeerRpcReply>) { /* drops the reply */ }));
  ASSERT_TRUE(server.Attach(pair->b));

  Answer answer;
  const auto started = std::chrono::steady_clock::now();
  AskPeer(pair->a, pair->To("ping", milliseconds(30000)), answer.Sink());
  pair->PumpUntil([&] { return answer.Has(); });
  ASSERT_TRUE(answer.got.has_value());
  ASSERT_FALSE(*answer.got);
  EXPECT_EQ(answer.got->error().GetCode(), PeerRpcErr::NoAnswer) << answer.got->error().message;
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(10));
}

TEST(PeerRpcTest, AMalformedFirstFrameClosesTheChannel) {
  auto pair = Pair::Make();
  std::atomic<int> handled{0};
  PeerRpcServer::Options options =
      Serving([&](std::vector<std::vector<uint8_t>>, const std::string&, std::shared_ptr<PeerRpcReply>) { ++handled; });
  options.frame_count = [](const std::vector<uint8_t>&) { return size_t{0}; };
  PeerRpcServer server(std::move(options));
  ASSERT_TRUE(server.Attach(pair->b));

  Answer answer;
  AskPeer(pair->a, pair->To("junk", milliseconds(30000)), answer.Sink());
  pair->PumpUntil([&] { return answer.Has(); });
  ASSERT_TRUE(answer.got.has_value());
  ASSERT_FALSE(*answer.got);
  EXPECT_EQ(answer.got->error().GetCode(), PeerRpcErr::NoAnswer);
  EXPECT_EQ(handled.load(), 0);
}

TEST(PeerRpcTest, AnAnswerAfterTheDeadlineIsTimedOutAndGoesNowhere) {
  auto pair = Pair::Make();
  std::shared_ptr<PeerRpcReply> held;
  PeerRpcServer server(Serving([&](std::vector<std::vector<uint8_t>>, const std::string&,
                                   std::shared_ptr<PeerRpcReply> reply) { held = std::move(reply); }));
  ASSERT_TRUE(server.Attach(pair->b));

  Answer answer;
  int answers = 0;
  AskPeer(pair->a, pair->To("slow", milliseconds(300)), [&](PeerRpcRoe value) {
    ++answers;
    answer.Sink()(std::move(value));
  });
  pair->PumpUntil([&] { return answer.Has(); });
  ASSERT_TRUE(answer.got.has_value());
  ASSERT_FALSE(*answer.got);
  EXPECT_EQ(answer.got->error().GetCode(), PeerRpcErr::TimedOut);
  ASSERT_NE(held, nullptr);
  held->Send(Bytes("late"));
  held.reset();
  pair->PumpUntil([] { return false; }, milliseconds(200));
  EXPECT_EQ(answers, 1) << "the request settled once";
}

TEST(PeerRpcTest, AFailedOpenIsNotOpenedWithThePortsOwnFailure) {
  auto pair = Pair::Make();
  Answer answer;
  PeerRpcRequest nowhere = pair->To("anyone?");
  nowhere.peer_id = pair->h->peer_id_a + "-nobody"; // no link, no address
  nowhere.reach = PeerReach::ExistingLinkOnly;
  AskPeer(pair->a, std::move(nowhere), answer.Sink());
  pair->PumpUntil([&] { return answer.Has(); });
  ASSERT_TRUE(answer.got.has_value());
  ASSERT_FALSE(*answer.got);
  EXPECT_EQ(answer.got->error().GetCode(), PeerRpcErr::NotOpened) << answer.got->error().message;
  ASSERT_TRUE(answer.got->error().open.has_value()) << "a transport maps the port's code";
  EXPECT_EQ(answer.got->error().open->GetCode(), pp::amp::PortOpenErr::NoAddress);
}

TEST(PeerRpcTest, ARequestThatCannotLeaveAnswersAtOnceOnTheCaller) {
  auto pair = Pair::Make();
  std::optional<PeerRpcRoe> no_port;
  AskPeer(nullptr, pair->To("x"), [&](PeerRpcRoe value) { no_port = std::move(value); });
  ASSERT_TRUE(no_port.has_value());
  EXPECT_EQ(no_port->error().GetCode(), PeerRpcErr::NotOpened);

  std::optional<PeerRpcRoe> no_peer;
  PeerRpcRequest nobody = pair->To("x");
  nobody.peer_id.clear();
  AskPeer(pair->a, std::move(nobody), [&](PeerRpcRoe value) { no_peer = std::move(value); });
  ASSERT_TRUE(no_peer.has_value());
  EXPECT_EQ(no_peer->error().GetCode(), PeerRpcErr::NotOpened);
}

TEST(PeerRpcTest, AfterStopNothingIsServed) {
  auto pair = Pair::Make();
  std::atomic<int> handled{0};
  PeerRpcServer server(
      Serving([&](std::vector<std::vector<uint8_t>>, const std::string&, std::shared_ptr<PeerRpcReply> reply) {
        ++handled;
        reply->Send(Bytes("ok"));
      }));
  ASSERT_TRUE(server.Attach(pair->b));
  server.Stop();

  Answer answer;
  AskPeer(pair->a, pair->To("ping", milliseconds(300)), answer.Sink()); // nothing serves: its deadline ends it
  pair->PumpUntil([&] { return answer.Has(); });
  ASSERT_TRUE(answer.got.has_value());
  EXPECT_FALSE(*answer.got);
  EXPECT_EQ(handled.load(), 0);
}

// A worker that waits for its answer while the lane runs on another thread (the app's driver).
TEST(PeerRpcTest, AskAndWaitAnswersWhileTheLaneRunsElsewhere) {
  auto pair = Pair::Make();
  PeerRpcServer server(Serving([](std::vector<std::vector<uint8_t>> frames, const std::string&,
                                  std::shared_ptr<PeerRpcReply> reply) { reply->Send(frames[0]); }));
  ASSERT_TRUE(server.Attach(pair->b));

  std::atomic<bool> done{false};
  std::thread lane([&] {
    while (!done.load()) {
      pair->h->PumpBoth();
      std::this_thread::sleep_for(milliseconds(1));
    }
  });
  PeerRpcRoe answer = AskPeerAndWait(pair->a, pair->To("sync"));
  done = true;
  lane.join();
  ASSERT_TRUE(answer) << answer.error().message;
  EXPECT_EQ(Text(answer.value()), "sync");
}

// A lane that never answers (stuck, or not driven) does not hold the worker past the deadline.
TEST(PeerRpcTest, AskAndWaitSettlesAtItsDeadlineWhateverTheLaneDoes) {
  auto pair = Pair::Make();
  const auto started = std::chrono::steady_clock::now();
  PeerRpcRoe answer = AskPeerAndWait(pair->a, pair->To("nobody drives", milliseconds(200)));
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(5));
  ASSERT_FALSE(answer);
  EXPECT_EQ(answer.error().GetCode(), PeerRpcErr::TimedOut);
  pair->PumpUntil([] { return false; }, milliseconds(100)); // the close it posted runs
}

// The link view's retry: a dial that failed waits out its backoff, and a prefetch keeps to that wait; TryNow clears it
// and dials at once. The dial times out on the harness's clock (dial_timeout, 8 s), so the first wait is counted in
// passes of that clock, never in wall time (a sleep's length differs by system). The backoff runs on the real clock
// (1 s, ±20 %); each later dial is posted and runs at the next pump, well inside it.
TEST(PeerPortsTest, TryNowDialsPastTheWaitAFailedDialLeft) {
  ASSERT_GE(sodium_init(), 0);
  auto created = mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  mesh::test::AmpMeshHarness& h = **created;
  ASSERT_TRUE(static_cast<bool>(h.runtime_a->RegisterEndpoint(h.peer_id_b, h.ma_b)));
  std::unique_ptr<PeerPorts> ports = AmpPeerPorts(*h.runtime_a);

  h.runtime_b->SetAcceptInbound(false);
  ports->Prefetch(h.peer_id_b);
  // Up to 30 s of the harness's clock, in 100 ms passes: past the dial's 8 s on every system.
  for (int pass = 0; pass < 300 && h.runtime_a->GetLinkSnapshot(h.peer_id_b).phase != amp::PeerLinkPhase::Backoff;
       ++pass) {
    h.clock->Advance(100);
    h.PumpBoth();
  }
  ASSERT_EQ(h.runtime_a->GetLinkSnapshot(h.peer_id_b).phase, amp::PeerLinkPhase::Backoff) << "the first dial failed";
  ASSERT_FALSE(h.runtime_a->IsConnected(h.peer_id_b));

  h.runtime_b->SetAcceptInbound(true);
  ports->Prefetch(h.peer_id_b);
  h.PumpUntil([&] { return h.runtime_a->IsConnected(h.peer_id_b); }, 50);
  EXPECT_FALSE(h.runtime_a->IsConnected(h.peer_id_b)) << "a prefetch keeps to the backoff";

  ports->TryNow(h.peer_id_b);
  h.PumpUntil([&] { return h.runtime_a->IsConnected(h.peer_id_b); }, 500);
  EXPECT_TRUE(h.runtime_a->IsConnected(h.peer_id_b)) << "TryNow dials past it";
}

// An address booked for the peer on another's word is not one to warm a chat by.
TEST(PeerPortsTest, AnAddressOnAnothersWordIsNotDialled) {
  ASSERT_GE(sodium_init(), 0);
  auto created = mesh::test::AmpMeshHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  mesh::test::AmpMeshHarness& h = **created;
  ASSERT_TRUE(static_cast<bool>(h.runtime_a->AppendEndpoint(h.peer_id_b, h.ma_b)));
  std::unique_ptr<PeerPorts> ports = AmpPeerPorts(*h.runtime_a);
  ports->Prefetch(h.peer_id_b);
  ports->TryNow(h.peer_id_b);
  h.PumpUntil([&] { return h.runtime_a->IsConnected(h.peer_id_b); }, 500);
  EXPECT_FALSE(h.runtime_a->IsConnected(h.peer_id_b));

  ASSERT_TRUE(static_cast<bool>(h.runtime_a->RegisterEndpoint(h.peer_id_b, h.ma_b)));
  ports->Prefetch(h.peer_id_b);
  h.PumpUntil([&] { return h.runtime_a->IsConnected(h.peer_id_b); }, 500);
  EXPECT_TRUE(h.runtime_a->IsConnected(h.peer_id_b)) << "the same address as its own";
}

// Targets that say nothing of the reach dial nobody; a caller that has judged its peers states theirs.
TEST(PeerTargetsTest, WithoutAStatedReachOnlyALinkThatIsUpIsUsed) {
  EXPECT_EQ(PeerTargets{}.ReachOf("key", "peer"), PeerReach::ExistingLinkOnly);
  EXPECT_EQ(PeerTargets::Itself(PeerReach::Full).ReachOf("key", "peer"), PeerReach::Full);
  EXPECT_EQ(PeerTargets::Itself(PeerReach::Full).PeerIdsOf("peer"), std::vector<std::string>{"peer"});
}

} // namespace
} // namespace pp::peer_rpc
