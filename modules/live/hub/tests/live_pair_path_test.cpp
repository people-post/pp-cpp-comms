// live-sessions S3: a pair leg's connect sequence (from calls' call_media_connect_coordinator_test): reach, open, retry
// on a fresh link, the watchdog, give-up, abort, shutdown; and its Diag channel lines.
#include "live/hub/LivePairPath.h"
#include "live/hub/LivePeerProbe.h"
#include "live/testing/FakeLivePolicy.h"
#include "live/testing/FakeSessionEngine.h"
#include "live/testing/LoopbackOutbox.h"
#include "live/testing/OnOwner.h"
#include "live/testing/PairPathFakes.h"

#include "common/Diag.h"
#include "live/types/MediaSessionsOwner.h"
#include "common/runtime/AppRuntime.h"
#include "core/diagnostics/DiagnosticsSelfCheck.h"
#include "core/diagnostics/LogFile.h"
#include "live/testing/LiveManualClock.h"
#include "mesh/reach/PeerReachCoordinator.h"

#include "mesh/types/MediaChannel.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

using live_testing::FakePairCircuitReach;
using live_testing::FakePairDial;
using live_testing::FakePairTransport;

constexpr const char* kPeer = "12D3KooWConnectPeer";

class LivePairPathTest : public ::testing::Test {
protected:
  void SetUp() override {
    AppRuntime::Initialize(MediaSessionsManualRuntimeConfig());
    AppRuntime::InitializeUI();
    dial_ = std::make_unique<FakePairDial>();
    circuit_ = std::make_unique<FakePairCircuitReach>(*dial_);
    transport_ = std::make_unique<FakePairTransport>();
    connect_ = std::make_unique<LivePairPath>("session:1", policy_, *transport_, Reach(*circuit_), wait_clock_);
    connect_->SetDialBudgetMsForTest(200);
    events_ = Loopback(connect_.get());
    dial_->connected.insert(kPeer);
  }

  void TearDown() override {
    OnMediaSessionsOwner([&] { connect_->Shutdown(); });
    AppRuntime::Shutdown();
    events_.reset();
    connect_.reset();
    transport_.reset();
    circuit_.reset();
    dial_.reset();
    AppRuntime::ShutdownUI();
  }

  /** What the pair reaches through: the fake dial and `circuit`, on a test lane. */
  LivePairReachDeps Reach(mesh::ICircuitHopReach& circuit) const {
    return {dial_.get(), &circuit, AppRuntime::MakeLaneForTesting()};
  }

  /** A connect as a product asks for it. */
  struct ConnectAsk {
    LivePairConnectParams params;
    LivePairCallbacks callbacks;
    LivePairIntent intent;
  };
  void Connect(ConnectAsk ask) { Connect(std::move(ask), Hooks()); }
  void Connect(ConnectAsk ask, LivePairConnectHooks hooks) {
    connect_->Start(std::move(ask.params), std::move(ask.callbacks), ask.intent, std::move(hooks), ++epoch_);
  }

  ConnectAsk Request() const {
    ConnectAsk r;
    r.params.session_id = "call:connect";
    r.params.peer_key = kPeer;
    r.params.media_key = ByteVector(32, 0x11);
    r.params.frame_context = "frames|pair"; // the product's seal context (calls: CallMediaPairContext)
    r.params.offerer = true;
    r.intent.peer_keys = {kPeer};
    r.intent.offerer = true;
    return r;
  }

  LivePairConnectHooks Hooks() {
    LivePairConnectHooks h;
    h.on_link = [this](const LivePairLink link) { last_link_ = link; };
    h.on_finished = [this](LiveTransportRoe r) {
      ++finished_;
      result_ = std::move(r);
    };
    return h;
  }

  /** The fixture plays the bridge: `coordinator`'s events come back to it on the calls owner. */
  static std::unique_ptr<LoopbackOutbox<ConnectEvent>> Loopback(LivePairPath* coordinator) {
    auto loop = std::make_unique<LoopbackOutbox<ConnectEvent>>(
        [coordinator](ConnectEvent& event) { coordinator->Handle(event); });
    coordinator->SetConnectOutbox(loop->Get());
    return loop;
  }

  /** Pump UI and the calls owner until `done` or the budget runs out. */
  static bool PumpUntil(const std::function<bool()>& done, std::chrono::milliseconds budget) {
    const auto until = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < until) {
      AppRuntime::RunUIAndOwnerTasks();
      if (done()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    AppRuntime::RunUIAndOwnerTasks();
    return done();
  }

  static void PumpFor(std::chrono::milliseconds span) {
    (void)PumpUntil([] { return false; }, span);
  }

  std::unique_ptr<FakePairDial> dial_;
  std::unique_ptr<FakePairCircuitReach> circuit_;
  live_testing::LiveManualClock wait_clock_{1'000};
  std::unique_ptr<FakePairTransport> transport_;
  live_testing::FakeLivePolicy policy_;
  std::unique_ptr<LivePairPath> connect_;
  /** Reset before `connect_`: its queued events point at the coordinator. */
  std::unique_ptr<LoopbackOutbox<ConnectEvent>> events_;
  uint64_t epoch_ = 0; // the session's path epoch: each Start runs under a fresh one, as the session bumps it
  int finished_ = 0;
  std::optional<LiveTransportRoe> result_;
  LivePairLink last_link_;
};

TEST_F(LivePairPathTest, ConnectsOnFirstAttempt) {
  OnMediaSessionsOwner([&] { Connect(Request()); });
  EXPECT_TRUE(connect_->InFlight());
  ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(5)));
  ASSERT_TRUE(result_ && *result_);
  EXPECT_EQ(finished_, 1);
  EXPECT_EQ(transport_->connect_calls, 1);
  EXPECT_EQ(last_link_.kind, LiveLinkKind::Direct);
  EXPECT_FALSE(connect_->InFlight());
}

// Both roles dial at once (V049): the peer's hello can be admitted on the transport's strand while this attempt
// reaches its link. The attempt's clean start leaves that decision to the transport, so the admitted leg stays — it
// used to read IsActive() first and then Detach, dropping a hello admitted in between (both sides then failed with
// "call-media stream closed (peer_close)").
TEST_F(LivePairPathTest, AttemptKeepsAHelloAdmittedWhileItReached) {
  transport_->hello_admitted_before_detach = true;
  OnMediaSessionsOwner([&] { Connect(Request()); });
  ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(5)));
  ASSERT_TRUE(result_ && *result_) << result_->error().message;
  EXPECT_EQ(transport_->detach_unless_active_calls, 1);
  EXPECT_EQ(transport_->detach_calls, 0) << "the admitted leg must not be detached";
}

// An attempt that failed on a reused "connected" link makes the next reach drop it and redial.
TEST_F(LivePairPathTest, FailureOnReusedLinkRedialsFresh) {
  transport_->fail_first_n = 1;
  OnMediaSessionsOwner([&] { Connect(Request()); });
  ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(10)));
  ASSERT_TRUE(result_ && *result_) << result_->error().message;
  EXPECT_EQ(transport_->connect_calls, 2);
  EXPECT_EQ(dial_->drop_calls, 1) << "second reach must drop the stale link";
}

// The watchdog fails only the stuck attempt; the next attempt still runs.
TEST_F(LivePairPathTest, WatchdogFailsOnlyTheAttempt) {
  connect_->SetAttemptTimeoutMsForTest(100);
  transport_->hang_first_n = 1;
  OnMediaSessionsOwner([&] { Connect(Request()); });
  ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(10)));
  ASSERT_TRUE(result_ && *result_);
  EXPECT_EQ(transport_->connect_calls, 2);
  EXPECT_GE(transport_->detach_calls, 1) << "watchdog detaches the stuck attempt";
  // The hung attempt completing late must not finish the sequence a second time.
  if (transport_->pending) {
    transport_->pending(LiveTransportFailure::Of(LiveTransportErr::Timeout, "late"));
  }
  PumpFor(std::chrono::milliseconds(100));
  EXPECT_EQ(finished_, 1);
}

TEST_F(LivePairPathTest, GivesUpAfterAllAttempts) {
  transport_->fail_first_n = 100;
  OnMediaSessionsOwner([&] { Connect(Request()); });
  ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(20)));
  ASSERT_TRUE(result_);
  ASSERT_FALSE(*result_);
  EXPECT_EQ(result_->error().GetCode(), transport_->fail_code) << "the last attempt's code, not its text";
  EXPECT_EQ(transport_->connect_calls, 5);
  EXPECT_FALSE(connect_->InFlight());
}

// --- the connect sequence's lines of the Diag channel --------------------------------------------------------

/** A circuit step that finds the target parked on no relay, as field reports read. */
class RefusingCircuitReach final : public mesh::ICircuitHopReach {
public:
  mesh::CircuitReachRoe TryEnsureHopReachable(const std::string&) override { return {}; }
  mesh::CircuitReachRoe TryEnsurePeerReachable(const std::string&) override { return {}; }
  void TryEnsurePeerReachableAsync(const std::string&, mesh::CircuitReachDone on_done, bool) override {
    on_done(mesh::CircuitReachFailure::Of(mesh::CircuitReachErr::TargetNotReserved,
                                          "circuit hop reach failed [tunnel: circuit-relay: refused [relay: circuit "
                                          "target peer endpoint not registered]]"));
  }
};

class LiveConnectDiagSequenceTest : public LivePairPathTest {
protected:
  void SetUp() override {
    LivePairPathTest::SetUp();
    dir_ = std::filesystem::temp_directory_path() /
           (std::string("pp-comms-call-diag-") + ::testing::UnitTest::GetInstance()->current_test_info()->name());
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
    std::filesystem::create_directories(dir_ / "logs", ec);
    diag_path_ = LogFile::InstallDiag(LogFile::DefaultPath(dir_.string()));
    LiveConnectEnv env;
    env.local.v4_private = 1;
    env.local.v6_global = 2;
    env.attachment_known = true;
    env.attachment.online = true;
    env.attachment.cellular = true;
    env.relays_surface = 9;
    env.relays_connected = 4;
    env.relays_held_down = 2;
    env.peer_state = mesh::PeerReachState::Down;
    env.peer_fail = mesh::PeerReachFailure::NoAnswer;
    env.peer_fails_in_row = 3;
    env.peer_pref_family = 6;
    diag_env_ = [env](const std::string&) { return env; };
    SetReach(*circuit_);
  }
  void TearDown() override {
    LivePairPathTest::TearDown();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  void SetReach(mesh::ICircuitHopReach& circuit) {
    LivePairReachDeps reach = Reach(circuit);
    reach.diag_env = diag_env_;
    connect_->SetReach(reach);
  }

  ConnectAsk RequestFor(const std::string& session_id) const {
    ConnectAsk r = Request();
    r.params.session_id = session_id;
    return r;
  }

  /** The event lines of this run, each without its timestamp prefix. */
  std::vector<std::string> Lines() const {
    std::ifstream in(diag_path_);
    std::vector<std::string> out;
    for (std::string line; std::getline(in, line);) {
      const auto at = line.find("[Diag] ");
      if (at != std::string::npos) {
        out.push_back(line.substr(at + 7));
      }
    }
    return out;
  }

  std::filesystem::path dir_;
  std::string diag_path_;
  LiveConnectEnvProbe diag_env_;
};

TEST_F(LiveConnectDiagSequenceTest, SuccessWritesNetReachAndResult) {
  OnMediaSessionsOwner([&] { Connect(RequestFor("call:5ca1ab0100000000")); });
  ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(5)));
  ASSERT_TRUE(result_ && *result_);
  const std::vector<std::string> lines = Lines();
  ASSERT_EQ(lines.size(), 3u) << ::testing::PrintToString(lines);
  EXPECT_EQ(lines[0],
            "event=call.net call=5ca1ab01 role=caller known=1 online=1 cellular=1 expensive=0 v4_private=1 "
            "v4_public=0 v6_global=2 v6_other=0 relays=9 relays_up=4 relays_down=2 peer_state=down "
            "peer_fail=no_answer peer_fails=3");
  EXPECT_EQ(
      lines[1].rfind("event=call.reach call=5ca1ab01 role=caller attempt=1 ok=1 kind=direct family=6 reused=1 ms=", 0),
      0u)
      << lines[1];
  EXPECT_EQ(lines[2].rfind("event=call.result call=5ca1ab01 role=caller ok=1 attempts=1 ms=", 0), 0u) << lines[2];
  EXPECT_NE(lines[2].find(" kind=direct family=6"), std::string::npos) << lines[2];
  EXPECT_EQ(lines[2].find("err="), std::string::npos) << "a success carries no failure keys";
}

TEST_F(LiveConnectDiagSequenceTest, GiveUpWritesOneReachLinePerAttemptAndTheReason) {
  transport_->fail_first_n = 100;
  transport_->fail_code = LiveTransportErr::Timeout;
  OnMediaSessionsOwner([&] { Connect(RequestFor("call:5ca1ab0200000000")); });
  ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(20)));
  ASSERT_TRUE(result_ && !*result_);
  const std::vector<std::string> lines = Lines();
  ASSERT_EQ(lines.size(), 7u) << ::testing::PrintToString(lines); // net, five attempts, result
  EXPECT_EQ(lines.front().rfind("event=call.net ", 0), 0u);
  for (size_t i = 1; i <= 5; ++i) {
    EXPECT_EQ(lines[i].rfind("event=call.reach call=5ca1ab02 role=caller attempt=" + std::to_string(i) + " ok=1", 0),
              0u)
        << lines[i];
  }
  EXPECT_EQ(lines.back().rfind("event=call.result call=5ca1ab02 role=caller ok=0 attempts=5 ms=", 0), 0u)
      << lines.back();
  EXPECT_NE(lines.back().find(" err=timeout reach_err=none why=none relays=9 relays_up=4 peer_state=down "
                              "peer_fail=no_answer peer_fails=3"),
            std::string::npos)
      << lines.back();
}

TEST_F(LiveConnectDiagSequenceTest, ARefusedCircuitIsNamedWithoutItsText) {
  dial_->connected.clear();
  RefusingCircuitReach refusing;
  SetReach(refusing);
  OnMediaSessionsOwner([&] { Connect(RequestFor("call:5ca1ab0300000000")); });
  ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(20)));
  ASSERT_TRUE(result_ && !*result_);
  const std::vector<std::string> lines = Lines();
  ASSERT_GE(lines.size(), 3u) << ::testing::PrintToString(lines);
  EXPECT_NE(lines[1].find("event=call.reach call=5ca1ab03 role=caller attempt=1 ok=0 err="), std::string::npos)
      << lines[1];
  EXPECT_NE(lines.back().find("ok=0 attempts=1"), std::string::npos) << lines.back();
  EXPECT_NE(lines.back().find(" err=unreachable reach_err="), std::string::npos) << lines.back();
  for (const std::string& line : lines) {
    EXPECT_EQ(line.find("endpoint"), std::string::npos) << "no message text in a line: " << line;
  }
}

// Whatever the sequence wrote must pass the gate every send goes through, or no send happens at all.
TEST_F(LiveConnectDiagSequenceTest, TheLinesPassTheBundleSelfCheck) {
  OnMediaSessionsOwner([&] { Connect(RequestFor("call:5ca1ab0400000000")); });
  ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(5)));
  std::ifstream in(diag_path_);
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  ASSERT_FALSE(text.empty());
  EXPECT_EQ(SelfCheck(text, {}), std::nullopt) << text;
}

// A retry loop cannot flood the file: each event is capped per call.
TEST_F(LiveConnectDiagSequenceTest, ARestartLoopIsBoundedPerSession) {
  for (int i = 0; i < 20; ++i) {
    finished_ = 0;
    OnMediaSessionsOwner([&] { Connect(RequestFor("call:5ca1ab0500000000")); });
    ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(5)));
    transport_->active = false;
  }
  size_t nets = 0;
  for (const std::string& line : Lines()) {
    nets += line.rfind("event=call.net ", 0) == 0 ? 1 : 0;
  }
  EXPECT_EQ(nets, static_cast<size_t>(LiveDiagBudget::kPerEventPerSession)) << ::testing::PrintToString(Lines());
}

// A peer reach that found no link ends the sequence with this layer's code (the reach's chain kept).
TEST(LivePairPathWrapTest, AReachFailureIsWrappedAsTransportCodes) {
  using ReachErr = mesh::PeerReachCoordinator::Err;
  const auto wrap = [](ReachErr code) {
    return LivePairPath::WrapReachFailure(mesh::PeerReachCoordinator::Failure::Of(code, "why"));
  };
  EXPECT_EQ(wrap(ReachErr::NoEndpoint).GetCode(), LiveTransportErr::Unreachable);
  EXPECT_EQ(wrap(ReachErr::NotConnected).GetCode(), LiveTransportErr::Unreachable);
  EXPECT_EQ(wrap(ReachErr::CircuitFailed).GetCode(), LiveTransportErr::Unreachable);
  EXPECT_EQ(wrap(ReachErr::NoAnswer).GetCode(), LiveTransportErr::Timeout);
  EXPECT_EQ(wrap(ReachErr::TransportFailed).GetCode(), LiveTransportErr::StaleLink);
  EXPECT_EQ(wrap(ReachErr::Cancelled).GetCode(), LiveTransportErr::Aborted);
  EXPECT_EQ(wrap(ReachErr::VersionMismatch).GetCode(), LiveTransportErr::Unreachable);
  EXPECT_NE(wrap(ReachErr::NoAnswer).message.find("why"), std::string::npos);
}

// Live's words (calls-through-live CT001): the product gives whom and in which role, live builds the connect's reach.
TEST_F(LivePairPathTest, ConnectsFromTheProductsIntent) {
  std::optional<LivePairLink> link;
  LivePairConnectHooks hooks = Hooks();
  hooks.on_link = [&link](const LivePairLink settled) { link = settled; };
  OnMediaSessionsOwner([&] { Connect(Request(), std::move(hooks)); });
  ASSERT_TRUE(PumpUntil([&] { return finished_ > 0; }, std::chrono::seconds(5)));
  ASSERT_TRUE(result_ && *result_) << result_->error().message;
  ASSERT_TRUE(link.has_value());
  EXPECT_EQ(link->kind, LiveLinkKind::Direct);
  EXPECT_FALSE(link->punched);
}

// A reach beside the connect (here a re-anchor) settles in live's words.
TEST_F(LivePairPathTest, AReachBesideTheConnectSettlesInLivesWords) {
  LivePairIntent intent;
  intent.peer_keys = {kPeer};
  std::mutex mu;
  std::optional<LivePairReachRoe> reached;
  LivePairReachId id = 0;
  OnMediaSessionsOwner([&] {
    id = connect_->Reach(LivePairReachCase::Reanchor, intent, [&](LivePairReachRoe roe) {
      std::lock_guard lock(mu);
      reached = std::move(roe);
    });
  });
  EXPECT_NE(id, 0u);
  ASSERT_TRUE(PumpUntil(
      [&] {
        std::lock_guard lock(mu);
        return reached.has_value();
      },
      std::chrono::seconds(5)));
  std::lock_guard lock(mu);
  ASSERT_TRUE(*reached) << reached->error().message;
  EXPECT_EQ((*reached)->kind, LiveLinkKind::Direct);
}

// A cancelled reach ends at once, Aborted, as a connect's reach does.
TEST_F(LivePairPathTest, ACancelledReachEndsAborted) {
  {
    std::lock_guard lock(dial_->mu);
    dial_->connected.clear(); // the answerer awaits a link that does not come
  }
  LivePairIntent intent;
  intent.peer_keys = {kPeer};
  intent.offerer = false;
  int done = 0;
  std::optional<LiveTransportErr> code;
  OnMediaSessionsOwner([&] {
    const LivePairReachId id = connect_->Reach(LivePairReachCase::TxOnlyEscalate, intent, [&](LivePairReachRoe roe) {
      ++done;
      if (!roe) {
        code = roe.error().GetCode();
      }
    });
    connect_->CancelReach(id);
  });
  EXPECT_EQ(done, 1);
  EXPECT_EQ(code, LiveTransportErr::Aborted);
  PumpFor(std::chrono::milliseconds(300)); // past the test's dial budget: it ran once
  EXPECT_EQ(done, 1);
}

// Cancel / abort: abort clears InFlight itself and completes nothing.
TEST_F(LivePairPathTest, AbortClearsInFlightWithoutFinishing) {
  connect_->SetAttemptTimeoutMsForTest(100);
  transport_->hang_first_n = 1;
  OnMediaSessionsOwner([&] { Connect(Request()); });
  ASSERT_TRUE(PumpUntil([&] { return transport_->connect_calls > 0; }, std::chrono::seconds(5)));
  OnMediaSessionsOwner([&] { connect_->Abort(); });
  EXPECT_FALSE(connect_->InFlight());
  if (transport_->pending) {
    transport_->pending({});
  }
  PumpFor(std::chrono::milliseconds(1300)); // past the watchdog
  EXPECT_EQ(finished_, 0);
  EXPECT_EQ(transport_->connect_calls, 1) << "no retry after abort";
}

// A give-up posted before a restart must not reach the handler (it would fail the new session).
TEST_F(LivePairPathTest, StaleGiveUpIsNotDelivered) {
  transport_->fail_first_n = 100;
  // The last attempt's failure reports the give-up as an event; a restart / stop lands before it
  // is handled. Queued behind the attempt's result, so it runs between the give-up and its delivery.
  transport_->after_fail = [this](int attempt) {
    if (attempt == 5) {
      AppRuntime::PostTo(kMediaSessionsOwner, [this]() {
        EXPECT_FALSE(connect_->InFlight()) << "sequence already gave up";
        connect_->Abort();
      });
    }
  };
  OnMediaSessionsOwner([&] { Connect(Request()); });
  ASSERT_TRUE(PumpUntil([&] { return transport_->connect_calls >= 5; }, std::chrono::seconds(20)));
  PumpFor(std::chrono::milliseconds(200));
  EXPECT_EQ(finished_, 0);
}

TEST_F(LivePairPathTest, ShutdownRejectsStart) {
  OnMediaSessionsOwner([&] { connect_->Shutdown(); });
  std::string failure;
  auto req = Request();
  req.callbacks.on_failed = [&failure](const LiveTransportFailure& why) { failure = why.message; };
  OnMediaSessionsOwner([&] { Connect(std::move(req)); });
  EXPECT_EQ(failure, "shutdown in progress");
  EXPECT_FALSE(connect_->InFlight());
  EXPECT_EQ(transport_->connect_calls, 0);
}

// --- The pair's reach (calls-through-live C2) ------------------------------------------------------------------------

// Why a connect failed is the pair's to say: only a seed park that ran to its deadline, in this connect.
TEST_F(LivePairPathTest, ASeedParkThatRanOutSaysNoSeedWasReachable) {
  std::mutex mu;
  std::function<void(bool)> parked;
  int timeout_ms = 0;
  LivePairReachDeps reach = Reach(*circuit_);
  reach.seed_park_await = [&](std::function<void(bool)> done, const int budget_ms) {
    std::lock_guard lock(mu);
    parked = std::move(done);
    timeout_ms = budget_ms;
  };
  const auto take_park = [&] {
    std::lock_guard lock(mu);
    return std::exchange(parked, {});
  };
  const auto has_park = [&] {
    std::lock_guard lock(mu);
    return static_cast<bool>(parked);
  };
  dial_->connected.clear(); // no link yet: the reach waits for a seed before its circuit
  OnMediaSessionsOwner([&] { connect_->SetReach(reach); });

  OnMediaSessionsOwner([&] { Connect(Request()); });
  ASSERT_TRUE(PumpUntil(has_park, std::chrono::seconds(5)));
  EXPECT_FALSE(connect_->SeedUnreachable());
  wait_clock_.Advance(timeout_ms);
  take_park()(false);
  EXPECT_TRUE(connect_->SeedUnreachable());

  // The next connect is judged afresh, and a park still out from this one says nothing about it.
  dial_->connected.clear();
  OnMediaSessionsOwner([&] {
    connect_->ClearSeedOutcome();
    Connect(Request());
  });
  EXPECT_FALSE(connect_->SeedUnreachable());
  ASSERT_TRUE(PumpUntil(has_park, std::chrono::seconds(5)));
  OnMediaSessionsOwner([&] { connect_->ClearSeedOutcome(); });
  wait_clock_.Advance(timeout_ms);
  take_park()(false);
  EXPECT_FALSE(connect_->SeedUnreachable());
}

TEST_F(LivePairPathTest, WithNoReachAPunchFailsInTransportCodes) {
  EXPECT_TRUE(connect_->HasCircuitReach());
  OnMediaSessionsOwner([&] { connect_->SetReach({}); }); // the mesh stopped
  EXPECT_FALSE(connect_->HasCircuitReach());
  std::optional<LiveTransportRoe> punched;
  OnMediaSessionsOwner([&] { connect_->PunchForDirect(kPeer, [&](LiveTransportRoe up) { punched = std::move(up); }); });
  ASSERT_TRUE(punched.has_value());
  EXPECT_FALSE(*punched);
}

TEST_F(LivePairPathTest, AProbeSaysWhetherThePeersDeviceAnswers) {
  std::atomic<int> yes{0};
  std::atomic<int> no{0};
  const auto count = [&](const bool reached) { ++(reached ? yes : no); };
  LivePeerProbe probe(Reach(*circuit_));
  probe.Probe(kPeer, count);
  ASSERT_TRUE(PumpUntil([&] { return yes == 1; }, std::chrono::seconds(5)));
  EXPECT_EQ(no, 0);

  LivePeerProbe no_mesh(LivePairReachDeps{});
  no_mesh.Probe(kPeer, count);
  EXPECT_EQ(no, 1) << "no mesh to probe through: at once";
}

// --- The receive side, on the transport's I/O (DESIGN § Threads rules 1–2) ------------------------------------------

/** An outbox that counts what it is given (any thread), for the unbound-stream asks. */
OwnerOutbox<LivePairStreamUnbound> CountingOutbox(std::shared_ptr<std::atomic<int>> asks) {
  OwnerOutbox<LivePairStreamUnbound>::Sink sink;
  sink.emit = [asks](LivePairStreamUnbound) { asks->fetch_add(1); };
  return OwnerOutbox<LivePairStreamUnbound>(std::move(sink));
}

class LivePairReceiveTest : public ::testing::Test {
protected:
  void Receive(uint32_t fixed_stream, uint32_t seq) {
    LiveFrameInfo info;
    info.seq = seq;
    LivePairPath::Receive(gate_, handle_, unbound_, clock_, "session:pair", fixed_stream, 0, info, {1, 2, 3});
  }

  live_testing::FakeSessionEngine engine_;
  LiveEngineHandle handle_{"session:pair", engine_};
  LivePairPath::ReceiveGate gate_;
  std::shared_ptr<std::atomic<int>> asks_ = std::make_shared<std::atomic<int>>(0);
  OwnerOutbox<LivePairStreamUnbound> unbound_ = CountingOutbox(asks_);
  live_testing::LiveManualClock clock_{10'000};
};

// The data track (traffic-classes TC009): a pair's data frame goes to the session's data track, never the engine, and
// it does not mark the peer heard (V067 is audio's and video's) — even with no engine running.
TEST_F(LivePairReceiveTest, ADataFrameGoesToTheDataTrackNotTheEngineAndSaysThePeerIsThere) {
  auto plane = std::make_shared<LiveDataPlane>();
  plane->Enable(1);
  std::vector<LiveDataMessage> got;
  plane->SetHandlers([&](const LiveDataMessage& m) { got.push_back(m); }, {});
  gate_.data = plane;
  LiveFrameInfo info;
  info.seq = 1;
  info.instance = 0xCC;
  const std::vector<uint8_t> message{'h', 'i'};
  LivePairPath::Receive(gate_, handle_, unbound_, clock_, "session:pair", 7, mesh::DataChannel(1), info,
                        EncodeLiveDataPayload(400, message));
  ASSERT_EQ(got.size(), 1u);
  EXPECT_EQ(got[0].stream_id, 7u);
  EXPECT_EQ(got[0].channel, 1);
  EXPECT_EQ(got[0].message, message);
  EXPECT_TRUE(engine_.Inbound().empty());
  EXPECT_EQ(gate_.last_frame_ms.load(), clock_.NowMs()) << "the peer is heard by its data too (V067)";
}

TEST_F(LivePairReceiveTest, AFrameReachesTheEngineOnlyWhileTheGateAndTheEngineSaySo) {
  Receive(7, 1);
  EXPECT_TRUE(engine_.Inbound().empty()) << "the engine runs no session of this one";
  ASSERT_TRUE(engine_.StartDuplex("session:pair", {}));
  Receive(7, 2);
  EXPECT_EQ(engine_.Inbound(), std::vector<uint32_t>{7}) << "an outbound bundle's stream is its dialed peer's";
  auto relay = std::make_shared<std::atomic<bool>>(true);
  gate_.relay_carries_media = relay;
  Receive(7, 3);
  EXPECT_EQ(engine_.Inbound().size(), 1u) << "the relay seat carries the media: the pair's frames drop";
  relay->store(false);
  gate_.open.store(false);
  Receive(7, 4);
  EXPECT_EQ(engine_.Inbound().size(), 1u) << "the owner's path went: frames in flight drop";
}

TEST_F(LivePairReceiveTest, AnUnboundStreamAsksTheOwnerAtMostEvery250Ms) {
  ASSERT_TRUE(engine_.StartDuplex("session:pair", {}));
  Receive(0, 1);
  Receive(0, 2);
  EXPECT_EQ(asks_->load(), 1) << "one ask, then quiet while it is answered";
  EXPECT_TRUE(engine_.Inbound().empty());
  clock_.Advance(250);
  Receive(0, 3);
  EXPECT_EQ(asks_->load(), 2);
  gate_.remote_stream.store(9);
  Receive(0, 4);
  EXPECT_EQ(engine_.Inbound(), std::vector<uint32_t>{9}) << "bound: the inbound bundle's frames go as that stream";
}

TEST_F(LivePairReceiveTest, IoFramesRaceTheOwnersGate) {
  // The transport's I/O delivers while the owner binds and unbinds the stream, hands the media to the relay seat and
  // back, and closes the gate at the end; nothing races (TSan) and no frame comes after the close.
  ASSERT_TRUE(engine_.StartDuplex("session:pair", {}));
  auto relay = std::make_shared<std::atomic<bool>>(false);
  gate_.relay_carries_media = relay;
  std::atomic<bool> stop{false};
  std::thread io([&] {
    for (uint32_t seq = 1; !stop.load(); ++seq) {
      Receive(seq % 3 == 0 ? 7 : 0, seq);
    }
  });
  for (int i = 0; i < 300; ++i) {
    gate_.remote_stream.store(i % 2 == 0 ? 9 : 0, std::memory_order_release);
    relay->store(i % 5 == 0, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  gate_.open.store(false, std::memory_order_release);
  const size_t delivered = engine_.Inbound().size();
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  stop = true;
  io.join();
  EXPECT_GT(delivered, 0u);
  EXPECT_LE(engine_.Inbound().size(), delivered + 1) << "at most the frame in flight at the close";
}
} // namespace
} // namespace pp::live
