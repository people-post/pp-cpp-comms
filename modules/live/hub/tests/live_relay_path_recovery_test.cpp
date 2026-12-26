// live-sessions S4b: a session's relay path's recovery (LiveRelayPath, the path manager's part before S5b) — the
// migrate flight and its generation, a move waiting for the flight, the attach wait on the policy's window, the seat's
// recovery on the policy's attempts, backoff and steady pace. Passive: its timers are delayed events through the outbox
// a test plays here (each `After` recorded, nothing run by itself).
#include "live/hub/LiveRelayPath.h"
#include "live/testing/LiveManualClock.h"
#include "live/testing/FakeLivePolicy.h"
#include "live/testing/FakeParticipantsOwner.h"
#include "live/testing/FakeRelayPathHost.h"
#include "live/testing/FakeLiveSignals.h"
#include "live/testing/FakeSessionEngine.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <thread>
#include <variant>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

using live_testing::FakeLivePolicy;
using live_testing::FakeLiveSignals;
using std::chrono::milliseconds;

/** The owner's side of the manager's outbox: what it asked to have back, and when. */
struct Timers {
  struct Due {
    milliseconds delay{0};
    LiveRelayPathEvent event;
    pp::OwnerExecutor::TimerId id = 0;
  };
  std::vector<Due> after;
  std::vector<pp::OwnerExecutor::TimerId> cancelled;
  pp::OwnerExecutor::TimerId next = 0;

  OwnerOutbox<LiveRelayPathEvent> Outbox() {
    OwnerOutbox<LiveRelayPathEvent>::Sink sink;
    sink.emit = [](LiveRelayPathEvent) {};
    sink.after = [this](milliseconds delay, LiveRelayPathEvent event) {
      after.push_back({delay, std::move(event), ++next});
      return next;
    };
    sink.cancel = [this](pp::OwnerExecutor::TimerId id) { cancelled.push_back(id); };
    return OwnerOutbox<LiveRelayPathEvent>(std::move(sink));
  }
};

/** A relay path with its lent parts (a seat on no relay, a fake engine): these tests drive its recovery alone. */
struct Rig {
  Rig(const ILivePolicy& policy, ILiveSignals& signals, const LiveClock& clock)
      : channel("session:1", "frames|session:1", handle, nullptr, clock),
        path("session:1", channel, seat, *handle, keys, participants, liveness, signals, policy, clock) {}
  live_testing::FakeSessionEngine engine;
  std::shared_ptr<LiveEngineHandle> handle = std::make_shared<LiveEngineHandle>("session:1", engine);
  LiveFrameChannel channel;
  LiveRelaySeat seat{[]() { return mesh::MediaRelayReachPorts{}; }};
  live_testing::FakeParticipantsOwner participants;
  ParticipantLivenessWatch liveness{LiveLivenessWindows{}};
  std::shared_ptr<LiveKeyRing> keys = std::make_shared<LiveKeyRing>();
  LiveRelayPath path;
};

FakeLivePolicy Policy() {
  FakeLivePolicy policy;
  policy.attach_wait = milliseconds(45'000);
  policy.recovery.quick_attempts = 3;
  policy.recovery.backoff = {milliseconds(400), milliseconds(800), milliseconds(1'200)};
  policy.recovery.steady_retry = milliseconds(3'000);
  return policy;
}

TEST(LiveRelayPathRecoveryTest, AFlightFencesEveryEarlierContinuation) {
  const FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock(1'000);
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  LiveRelayPath& paths = rig.path;
  EXPECT_FALSE(paths.InFlight());
  EXPECT_TRUE(paths.IsGenerationCurrent(0)) << "unfenced";

  const uint64_t first = paths.ClaimFlight();
  EXPECT_TRUE(paths.InFlight());
  EXPECT_TRUE(paths.OwnsFlight(first));
  EXPECT_TRUE(paths.IsGenerationCurrent(first));
  const uint64_t second = paths.ClaimFlight();
  EXPECT_FALSE(paths.IsGenerationCurrent(first)) << "a newer flight fences the older one's continuations";
  EXPECT_FALSE(paths.OwnsFlight(first));
  EXPECT_TRUE(paths.OwnsFlight(second));
  paths.ReleaseFlight();
  EXPECT_FALSE(paths.InFlight());

  // A take ends the flight while it is current; a stop fences everything.
  const LiveRelayPath::Take take = paths.BeginTake();
  EXPECT_TRUE(paths.TakeCurrent(take));
  EXPECT_TRUE(paths.EndTake(take));
  EXPECT_FALSE(paths.InFlight());
  const uint64_t third = paths.ClaimFlight();
  paths.CancelFlights();
  EXPECT_FALSE(paths.IsGenerationCurrent(second));
  EXPECT_FALSE(paths.EndFlight(third)) << "a stale take ends nothing";
  EXPECT_TRUE(paths.InFlight()) << "the flight is the stop's to clear, not the stale take's";
}

TEST(LiveRelayPathRecoveryTest, TheRelaysAndAMoveWaitingForTheFlight) {
  const FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock;
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  LiveRelayPath& paths = rig.path;
  paths.SetAttachingRelay("relay:a");
  EXPECT_EQ(paths.AttachingRelay(), "relay:a");
  paths.SetAttachedRelay("relay:a");
  paths.SetAttachingRelay({});
  EXPECT_EQ(paths.AttachedRelay(), "relay:a");
  paths.SetAttachingRelay("relay:b");
  paths.LeaveRelay();
  EXPECT_TRUE(paths.AttachedRelay().empty());
  EXPECT_TRUE(paths.AttachingRelay().empty());

  using Next = LiveRelayPath::NextTake;
  EXPECT_TRUE(paths.HoldNext({Next::Kind::Move, "relay:c", {}, 0, 0}));
  ASSERT_TRUE(paths.Next().has_value());
  EXPECT_EQ(paths.TakeNext()->relay, "relay:c");
  EXPECT_FALSE(paths.Next().has_value()) << "taken once";
  paths.HoldNext({Next::Kind::Move, "relay:d", {}, 0, 0});
  paths.ClearNext();
  EXPECT_FALSE(paths.TakeNext().has_value());
}

// One take, one next (live-sessions DESIGN): at most one take waits for the flight; the group's version picks it.
TEST(LiveRelayPathRecoveryTest, OneTakeWaitsAndTheGroupsVersionPicksIt) {
  using Next = LiveRelayPath::NextTake;
  const FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock;
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  LiveRelayPath& paths = rig.path;
  EXPECT_TRUE(paths.HoldNext({Next::Kind::Attach, "relay:a", {}, 7, 2}));
  EXPECT_TRUE(paths.HoldNext({Next::Kind::Attach, "relay:b", {}, 8, 2})) << "the latest of one version wins";
  EXPECT_FALSE(paths.HoldNext({Next::Kind::Attach, "relay:c", {}, 9, 1})) << "an older version is ignored";
  EXPECT_EQ(paths.Next()->relay, "relay:b");
  EXPECT_TRUE(paths.HoldNext({Next::Kind::Move, "relay:m", {}, 0, 2})) << "the product's own move";
  EXPECT_FALSE(paths.HoldNext({Next::Kind::Attach, "relay:n", {}, 9, 2})) << "a notice does not replace it";
  EXPECT_TRUE(paths.HoldNext({Next::Kind::Attach, "relay:v3", {}, 9, 3})) << "a newer version does";
  paths.ClearNext(Next::Kind::Move);
  EXPECT_TRUE(paths.Next().has_value()) << "only a waiting move would go";
  paths.ClearNext(Next::Kind::Attach);
  EXPECT_FALSE(paths.Next().has_value());
}

// The take in flight: one dial at a time — the same relay coalesces, another waits; it ends on its relay only, and at a
// stop (what the device's attach ticket did, now the session's own).
TEST(LiveRelayPathRecoveryTest, OneDialAtATime) {
  const FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock;
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  LiveRelayPath& paths = rig.path;
  using Dial = LiveRelayPath::DialStart;
  EXPECT_EQ(paths.BeginDial("relay:a"), Dial::Started);
  EXPECT_EQ(paths.DialingRelay(), "relay:a");
  EXPECT_EQ(paths.BeginDial("relay:a"), Dial::SameRelay);
  EXPECT_EQ(paths.BeginDial("relay:b"), Dial::OtherRelay);
  paths.EndDial("relay:b");
  EXPECT_EQ(paths.DialingRelay(), "relay:a") << "not that relay's dial to end";
  paths.EndDial("relay:a");
  EXPECT_TRUE(paths.DialingRelay().empty());
  EXPECT_EQ(paths.BeginDial("relay:b"), Dial::Started);
  paths.Stop();
  EXPECT_TRUE(paths.DialingRelay().empty()) << "a stop ends it";
}

TEST(LiveRelayPathRecoveryTest, MovesAreThePolicys) {
  FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock;
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  LiveRelayPath& paths = rig.path;
  EXPECT_TRUE(paths.MayMigrate(LiveMigration::RelayMove));
  policy.relay_move = false;
  EXPECT_FALSE(paths.MayMigrate(LiveMigration::RelayMove));
  EXPECT_FALSE(paths.MayMigrate(LiveMigration::RelayToPair));
  EXPECT_EQ(policy.asks.back(), "MayMigrate session:1");
}

TEST(LiveRelayPathRecoveryTest, TheAttachWaitRunsOnThePolicysWindowAndAStaleDeadlineIsDropped) {
  FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock(10'000);
  Timers timers;
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  LiveRelayPath& paths = rig.path;
  paths.SetOutbox(timers.Outbox());

  paths.BeginAttachWait();
  EXPECT_TRUE(paths.AttachWaiting());
  ASSERT_EQ(timers.after.size(), 1u);
  EXPECT_EQ(timers.after[0].delay, milliseconds(45'000)) << "the policy's wait";
  const auto first = std::get<live_relay_path_event::AttachWaitDue>(timers.after[0].event);

  // Waiting again re-arms: the first deadline is stale, its timer cancelled.
  clock.Advance(5'000);
  paths.BeginAttachWait();
  ASSERT_EQ(timers.after.size(), 2u);
  EXPECT_EQ(timers.cancelled, std::vector<pp::OwnerExecutor::TimerId>{1});
  const auto second = std::get<live_relay_path_event::AttachWaitDue>(timers.after[1].event);
  EXPECT_FALSE(paths.OnAttachWaitDue(first));
  EXPECT_TRUE(paths.OnAttachWaitDue(second));
  EXPECT_TRUE(paths.AttachWaiting()) << "the owner decides what a deadline means";
  paths.ExtendAttachWait(milliseconds(5'000)); // something is still under way: looked at again
  ASSERT_EQ(timers.after.size(), 3u);
  EXPECT_EQ(timers.after[2].delay, milliseconds(5'000));
  EXPECT_EQ(paths.AttachWaitExtensions(), 1);
  EXPECT_FALSE(paths.OnAttachWaitDue(second));
  EXPECT_TRUE(paths.OnAttachWaitDue(std::get<live_relay_path_event::AttachWaitDue>(timers.after[2].event)));

  // A stop cancels the deadline but leaves the wait; a clear ends it.
  paths.BeginAttachWait();
  EXPECT_EQ(paths.AttachWaitExtensions(), 0) << "a wait of its own";
  const auto third = std::get<live_relay_path_event::AttachWaitDue>(timers.after.back().event);
  paths.CancelAttachWaitTimer();
  EXPECT_FALSE(paths.OnAttachWaitDue(third));
  EXPECT_TRUE(paths.AttachWaiting());
  paths.ClearAttachWait();
  EXPECT_FALSE(paths.AttachWaiting());
  const size_t armed = timers.after.size();
  paths.ExtendAttachWait(milliseconds(5'000));
  EXPECT_EQ(timers.after.size(), armed) << "no wait: nothing to go on with";
}

TEST(LiveRelayPathRecoveryTest, TheSeatsRecoveryFollowsThePolicyAndStartsOverOnSuccessAndOnANetworkMove) {
  FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock;
  Timers timers;
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  LiveRelayPath& paths = rig.path;
  paths.SetOutbox(timers.Outbox());

  for (int n = 1; n <= 2; ++n) {
    EXPECT_FALSE(paths.QuickAttemptsSpent()) << n;
    EXPECT_EQ(paths.BeginAttempt(), n);
    EXPECT_TRUE(paths.AttemptInFlight());
    paths.AttemptEnded();
    EXPECT_EQ(paths.AttemptFailed(n), LiveRetryAfterFailure::Backoff) << n;
    ASSERT_EQ(timers.after.size(), static_cast<size_t>(n));
    EXPECT_EQ(timers.after.back().delay, milliseconds(400 * n)) << n;
    EXPECT_FALSE(std::get<live_relay_path_event::RetryDue>(timers.after.back().event).steady);
  }
  // The last quick attempt's failure earns no backoff: the steady pace takes over from it.
  EXPECT_EQ(paths.BeginAttempt(), 3);
  paths.AttemptEnded();
  EXPECT_TRUE(paths.QuickAttemptsSpent());
  EXPECT_EQ(paths.AttemptFailed(3), LiveRetryAfterFailure::SteadyPace);
  EXPECT_EQ(timers.after.size(), 2u);

  // Past the quick attempts: the steady pace, one at a time.
  EXPECT_FALSE(paths.SteadyRetryPending());
  paths.ScheduleSteadyRetry();
  EXPECT_TRUE(paths.SteadyRetryPending());
  EXPECT_EQ(timers.after.back().delay, milliseconds(3'000));
  EXPECT_TRUE(paths.OnRetryDue(std::get<live_relay_path_event::RetryDue>(timers.after.back().event)));
  EXPECT_FALSE(paths.SteadyRetryPending());
  EXPECT_FALSE(paths.OnRetryDue(live_relay_path_event::RetryDue{}));

  // A network move with the loop stopped (spent, none in flight): start over, and say so.
  EXPECT_TRUE(paths.RestartRecovery());
  EXPECT_EQ(paths.Attempts(), 0);
  // With an attempt in flight it starts over too, but the attempt goes on.
  for (int n = 1; n <= 3; ++n) {
    (void)paths.BeginAttempt();
    paths.AttemptEnded();
  }
  (void)paths.BeginAttempt();
  EXPECT_FALSE(paths.RestartRecovery());
  EXPECT_EQ(paths.Attempts(), 0);

  // Success starts over; a fresh seat counts nothing; a stop clears the attempt in flight.
  (void)paths.BeginAttempt();
  paths.AttemptSucceeded();
  EXPECT_EQ(paths.Attempts(), 0);
  (void)paths.BeginAttempt();
  paths.ResetRecovery();
  EXPECT_EQ(paths.Attempts(), 0);
  EXPECT_FALSE(paths.AttemptInFlight());
}

TEST(LiveRelayPathRecoveryTest, TheGenerationIsReadOnAnyThread) {
  // An attach's still-wanted check runs on the relay's I/O while the owner claims and cancels flights.
  const FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock;
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  LiveRelayPath& paths = rig.path;
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> reads{0};
  std::thread io([&] {
    while (!stop.load()) {
      const uint64_t gen = paths.Generation();
      (void)paths.IsGenerationCurrent(gen);
      reads.fetch_add(1);
    }
  });
  for (int i = 0; i < 1'000; ++i) {
    (void)paths.ClaimFlight();
    paths.CancelFlights();
  }
  while (reads.load() == 0) {
    std::this_thread::yield();
  }
  stop = true;
  io.join();
  EXPECT_EQ(paths.Generation(), 2'000u);
}

TEST(LiveRelayPathRecoveryTest, ASeatIsAnnouncedToEveryoneAndAgainTwoSecondsLater) {
  const FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock(1'000);
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  LiveRelayPath& paths = rig.path;
  Timers timers;
  paths.SetOutbox(timers.Outbox());
  paths.SetAttachedRelay("relay-a");

  const LiveSeatNotice notice{"relay-a", "/ip4/203.0.113.5/udp/4001/quic-v1", 77};
  paths.Announce(notice);
  ASSERT_EQ(signals.sent.size(), 1u);
  EXPECT_EQ(signals.sent[0].session, "session:1");
  EXPECT_TRUE(signals.sent[0].to.empty()) << "everyone else in the session";
  EXPECT_EQ(std::get<LiveSeatNotice>(signals.sent[0].signal), notice);
  ASSERT_EQ(timers.after.size(), 1u);
  EXPECT_EQ(timers.after[0].delay, milliseconds(2'000)) << "the repeat the traces pin (call_sfu_attach + 2 s)";
  EXPECT_EQ(kLiveSeatAnnounceRepeat, milliseconds(2'000));

  paths.OnAnnounceDue(std::get<live_relay_path_event::AnnounceDue>(timers.after[0].event), /*seated=*/true, 77);
  ASSERT_EQ(signals.sent.size(), 2u) << "still the seat announced: once more";
  EXPECT_EQ(std::get<LiveSeatNotice>(signals.sent[1].signal), notice);
  EXPECT_EQ(timers.after.size(), 1u) << "and only once";
}

TEST(LiveRelayPathRecoveryTest, ARepeatForASeatThatChangedSinceIsDropped) {
  const FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock(1'000);
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  LiveRelayPath& paths = rig.path;
  Timers timers;
  paths.SetOutbox(timers.Outbox());
  paths.SetAttachedRelay("relay-a");
  paths.Announce(LiveSeatNotice{"relay-a", "", 77});
  ASSERT_EQ(timers.after.size(), 1u);
  const auto due = std::get<live_relay_path_event::AnnounceDue>(timers.after[0].event);
  signals.sent.clear();

  paths.OnAnnounceDue(due, /*seated=*/false, 77);
  EXPECT_TRUE(signals.sent.empty()) << "the seat no longer carries the media";
  paths.OnAnnounceDue(due, /*seated=*/true, 78);
  EXPECT_TRUE(signals.sent.empty()) << "another stream published since";
  paths.SetAttachedRelay("relay-b");
  paths.OnAnnounceDue(due, /*seated=*/true, 77);
  EXPECT_TRUE(signals.sent.empty()) << "the session moved to another relay (V050): never the old seat";
  paths.LeaveRelay();
  paths.OnAnnounceDue(due, /*seated=*/true, 77);
  EXPECT_TRUE(signals.sent.empty());
}

TEST(LiveRelayPathRecoveryTest, AnAttachIsOneTakeAtATimeAndAFailedTakeEndsItsDial) {
  const FakeLivePolicy policy = Policy();
  live_testing::LiveManualClock clock;
  FakeLiveSignals signals;
  Rig rig(policy, signals, clock);
  live_testing::FakeRelayPathHost host("session:1", rig.engine);
  rig.path.SetHost(&host);
  LiveRelayPath& path = rig.path;

  const LiveSeatNotice relay_a{"peerA", "", 7};
  const LiveSeatNotice relay_b{"peerB", "", 7};
  EXPECT_EQ(path.BeginAttach(relay_a), LiveRelayPath::AttachStart::Started);
  EXPECT_EQ(path.DialingRelay(), "peerA");
  EXPECT_EQ(path.AttachingRelay(), "peerA");
  EXPECT_EQ(path.BeginAttach(relay_a), LiveRelayPath::AttachStart::SameRelay) << "joins the take in flight";
  EXPECT_EQ(path.BeginAttach(relay_b), LiveRelayPath::AttachStart::OtherRelay) << "waits: one take at a time";
  EXPECT_EQ(path.DialingRelay(), "peerA");

  host.has_key = false;
  LiveSeatAttach at;
  at.target = relay_a;
  std::optional<Roe<void>> taken;
  path.TakeAttached(at, [&](Roe<void> r) { taken = std::move(r); });
  ASSERT_TRUE(taken);
  EXPECT_FALSE(*taken) << "no key, no seat (fail closed)";
  EXPECT_TRUE(path.DialingRelay().empty()) << "a failed take ends its dial";
  EXPECT_TRUE(path.AttachingRelay().empty());
  EXPECT_EQ(path.BeginAttach(relay_b), LiveRelayPath::AttachStart::Started) << "so the next attach may start";
}

} // namespace
} // namespace pp::live
