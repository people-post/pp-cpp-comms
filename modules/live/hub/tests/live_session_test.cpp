// live-sessions S3: one session — the only one that starts and stops the engine, its legs reaching it only through the
// handle it lends them (V057), over the neutral engine port (LS005: headless, a fake port here); its one key ring.
#include "live/hub/LiveSession.h"

#include "live/types/MediaRelayStream.h"
#include "live/testing/FakeLivePolicy.h"
#include "live/testing/FakeLiveSignals.h"
#include "live/testing/FakeSessionEngine.h"

#include "live/testing/LiveManualClock.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>

#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "live/types/Names.h"

namespace pp::live {
namespace {

using live_testing::FakeLivePolicy;
using live_testing::FakeSessionEngine;

/** A product's policy whose liveness windows the clocks run on (any will do here). */
FakeLivePolicy Policy() {
  FakeLivePolicy policy;
  LiveLivenessWindows& windows = policy.liveness;
  windows.quiet_ms = 3'000;
  windows.gone_ms = 30'000;
  windows.never_heard_gone_ms = 75'000;
  windows.quiet_together_ms = 2'000;
  windows.shut_out_ms = 5'000;
  windows.rejoin_wait_ms = 15'000;
  windows.rejoin_asks_max = 2;
  windows.slept_gap_ms = 5'000;
  return policy;
}

TEST(LiveSessionTest, APathKnowsWhetherTheEngineRunsItsSessionAndForWhichPath) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession mine("session:1", engine, policy);
  LiveSession other("session:2", engine, policy);
  const std::shared_ptr<LiveEngineHandle> lent = mine.Engine();
  EXPECT_FALSE(lent->Runs());
  EXPECT_FALSE(lent->RunsAnother());

  ASSERT_TRUE(mine.StartEngine({}));
  EXPECT_EQ(engine.ActiveSessionId(), "session:1") << "the session starts the engine under its own id";
  mine.NoteEngineStarted(LivePathKind::RelaySeat);
  EXPECT_TRUE(lent->Runs());
  EXPECT_TRUE(lent->RunsOn(LivePathKind::RelaySeat));
  EXPECT_FALSE(lent->RunsOn(LivePathKind::Pair)) << "started for the relay seat, not the pair leg";
  EXPECT_FALSE(other.Engine()->Runs());
  EXPECT_TRUE(other.Engine()->RunsAnother()) << "another session's leg sees that someone else holds the media";

  mine.NoteEngineStarted(LivePathKind::Pair);
  EXPECT_TRUE(lent->RunsOn(LivePathKind::Pair)) << "a restart on the pair leg moves the fact with it";
  EXPECT_FALSE(lent->RunsOn(LivePathKind::RelaySeat));
}

TEST(LiveSessionTest, AStopFromAnywhereEndsIt) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession mine("session:1", engine, policy);
  ASSERT_TRUE(mine.StartEngine({}));
  mine.NoteEngineStarted(LivePathKind::Pair);
  ASSERT_TRUE(mine.Engine()->RunsOn(LivePathKind::Pair));
  engine.Stop(); // the device stopping a leftover, the seat letting go: not the session's own stop
  EXPECT_FALSE(mine.Engine()->Runs());
  EXPECT_FALSE(mine.Engine()->RunsOn(LivePathKind::Pair));
  EXPECT_FALSE(mine.EngineUp());

  ASSERT_TRUE(mine.StartEngine({}));
  EXPECT_TRUE(mine.EngineUp());
  mine.StopEngine();
  EXPECT_FALSE(mine.EngineUp());
}

TEST(LiveSessionTest, WritesReachTheEngineOnlyWhileItRunsTheSession) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession mine("session:1", engine, policy);
  LiveSession other("session:2", engine, policy);
  MediaPacket packet;
  packet.stream_id = 7;
  packet.payload = {1, 2, 3};
  EXPECT_FALSE(mine.Engine()->Deliver(packet)) << "no session runs";

  ASSERT_TRUE(mine.StartEngine({}));
  mine.NoteEngineStarted(LivePathKind::Pair);
  EXPECT_TRUE(mine.Engine()->Deliver(packet));
  EXPECT_FALSE(other.Engine()->Deliver(packet)) << "a packet for another session never reaches this session's";
  other.Engine()->ReleaseRemoteStream(7);
  other.Engine()->NoteOutboundDrop();
  other.Engine()->NoteUplinkBudget(64000);
  other.Engine()->ApplyTargets(MediaTargets{});
  EXPECT_TRUE(engine.Released().empty());
  EXPECT_EQ(engine.Drops(), 0u);
  EXPECT_EQ(engine.Budget(), 0);
  EXPECT_EQ(engine.Targets(), 0);

  mine.Engine()->ReleaseRemoteStream(7);
  mine.Engine()->NoteOutboundDrop();
  mine.Engine()->NoteUplinkBudget(64000);
  mine.Engine()->ApplyTargets(MediaTargets{});
  EXPECT_EQ(engine.Inbound(), std::vector<uint32_t>{7});
  EXPECT_EQ(engine.Released(), std::vector<uint32_t>{7});
  EXPECT_EQ(engine.Drops(), 1u);
  EXPECT_EQ(engine.Budget(), 64000);
  EXPECT_EQ(engine.Targets(), 1);
}

TEST(LiveSessionTest, OneKeyRingForTheWholeSession) {
  // DESIGN § Threads rule 3: the ring is created with the session and is the same for every leg and seat; a newer epoch
  // installed through one holder is what every other holder seals and opens with.
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession session("session:1", engine, policy);
  const std::shared_ptr<LiveKeyRing> first = session.Keys();
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(session.Keys(), first);
  first->Install(1, ByteVector(32, 0x11), 0);
  first->Install(2, ByteVector(32, 0x22), 10);
  EXPECT_EQ(session.Keys()->Current(20).epoch, 2u);
  EXPECT_EQ(session.Keys()->ForOpen(20).size(), 2u) << "epoch 1 opens for its grace";
}

TEST(LiveSessionTest, TheParticipantsClocksRunOnTheProductsWindows) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession session("session:1", engine, policy);
  EXPECT_EQ(policy.asks, std::vector<std::string>{"Liveness session:1"}) << "the windows are the policy's for it";
  EXPECT_EQ(&session.Policy(), &policy) << "lent for the session's life";
  LiveParticipants people; // the session's table, as the session applies each step
  (void)people.Admit("a", LiveRole::PublisherAndSubscriber);
  const auto step_at = [&](int64_t now, int64_t a_heard) {
    ParticipantLivenessSample sample;
    sample.our_media_live = true;
    sample.now_ms = now;
    sample.peers = {{"a", a_heard, people.Find("a")->Clock()}};
    ParticipantLivenessStep step = session.Liveness().Step(sample);
    people.ApplyLivenessStep(step);
    return step;
  };
  (void)step_at(1'000, 0);
  (void)step_at(2'000, 1'500);
  (void)step_at(3'000, 1'500);
  const ParticipantLivenessStep step = step_at(4'600, 1'500); // 3.1 s since a's last frame: past the quiet window
  EXPECT_EQ(step.quiet, std::vector<std::string>{"a"});
  EXPECT_TRUE(people.Find("a")->Clock().Quiet()) << "the participant's clock says so";
  EXPECT_EQ(people.Find("a")->State(), LiveParticipantState::Quiet);
}

/** A session whose engine runs it, with `who` admitted and each one's camera on. */
void AdmitWithCameras(LiveSession& session, const std::vector<LiveParticipantId>& who) {
  for (const LiveParticipantId& id : who) {
    (void)session.Admit(id);
    session.SetSenderState(id, LiveSenderState{.camera = true});
  }
}

std::vector<uint32_t> Streams(const std::vector<LiveParticipantId>& who) {
  std::vector<uint32_t> streams;
  for (const LiveParticipantId& id : who) {
    streams.push_back(PublisherStreamIdForIdentity(id));
  }
  return streams;
}

// The product's video wish: the first `count` in its order who send video, at most the engine's ceiling; the engine is
// told their streams, and the view says whose video is taken.
TEST(LiveSessionTest, TheVideoWishTakesTheFirstInItsOrderWhoSendVideo) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession session("session:1", engine, policy);
  session.SetSelf("account:me");
  ASSERT_TRUE(session.StartEngine({}));
  AdmitWithCameras(session, {"account:a", "account:b", "account:c", "account:d"});
  session.SetSenderState("account:b", LiveSenderState{.camera = false});
  EXPECT_FALSE(engine.WantedVideo()) << "no wish: the engine takes the first to send";
  EXPECT_FALSE(session.VideoTaken());

  session.SetVideoWish(
      LiveVideoWish{{"account:me", "account:b", "account:zed", "account:a", "account:a", "account:c", "account:d"}, 2});
  EXPECT_EQ(session.VideoTaken(), (std::vector<LiveParticipantId>{"account:a", "account:c"}))
      << "not self, not a camera that is off, not someone not in the session, nobody twice";
  EXPECT_EQ(engine.WantedVideo(), Streams({"account:a", "account:c"}));
  const LiveSessionView view = session.View();
  for (const LiveParticipantView& participant : view.participants) {
    EXPECT_EQ(participant.video_taken, participant.id == "account:a" || participant.id == "account:c")
        << participant.id;
  }

  session.SetSenderState("account:b", LiveSenderState{.camera = true});
  EXPECT_EQ(engine.WantedVideo(), Streams({"account:b", "account:a"})) << "b's camera came on: b comes first";
  session.SetSenderState("account:a", LiveSenderState{.camera = true, .camera_paused = true});
  EXPECT_EQ(engine.WantedVideo(), Streams({"account:b", "account:c"})) << "a paused: the next takes the place";
  session.Remove("account:b");
  EXPECT_EQ(engine.WantedVideo(), Streams({"account:c", "account:d"})) << "b left: the next takes the place";

  const int sets = engine.WantedVideoSets();
  session.SetSenderState("account:c", LiveSenderState{.muted = true, .camera = true});
  EXPECT_EQ(engine.WantedVideoSets(), sets) << "the same streams: the engine is not told again";

  session.SetVideoWish(std::nullopt);
  EXPECT_FALSE(engine.WantedVideo()) << "no wish: first come again";
  EXPECT_FALSE(session.VideoTaken());
  for (const LiveParticipantView& participant : session.View().participants) {
    EXPECT_TRUE(participant.video_taken) << "no wish: nobody's video is left out";
  }
}

TEST(LiveSessionTest, TheVideoWishIsCutToTheEnginesCeilingAndReachesAnEngineStartedLater) {
  FakeSessionEngine engine;
  engine.SetRemoteVideoCeiling(2);
  const FakeLivePolicy policy = Policy();
  LiveSession session("session:1", engine, policy);
  AdmitWithCameras(session, {"account:a", "account:b", "account:c"});
  session.SetVideoWish(LiveVideoWish{{"account:a", "account:b", "account:c"}, 8});
  EXPECT_EQ(session.VideoTaken(), (std::vector<LiveParticipantId>{"account:a", "account:b"})) << "the ceiling: 2";
  EXPECT_FALSE(engine.WantedVideo()) << "the engine does not run the session yet";

  ASSERT_TRUE(session.StartEngine({}));
  EXPECT_EQ(engine.WantedVideo(), Streams({"account:a", "account:b"})) << "told once it runs the session";

  session.SetVideoWish(LiveVideoWish{{"account:c"}, 0});
  EXPECT_EQ(engine.WantedVideo(), std::vector<uint32_t>{}) << "a count of 0: no video";
}

// MC004 4: the view says what this device hears of each participant; someone admitted and not heard yet reads heard.
TEST(LiveSessionTest, TheViewSaysWhatThisDeviceHearsOfEachParticipant) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession session("session:1", engine, policy);
  (void)session.Admit("account:bob");
  const LiveSessionView view = session.View();
  ASSERT_EQ(view.participants.size(), 1u);
  EXPECT_EQ(view.participants[0].hearing, LiveHearing::Heard);
  EXPECT_EQ(view.participants[0].hearing, LiveHearing::Heard);
  EXPECT_STREQ(LiveHearingName(LiveHearing::CantHear), "cant_hear");
}

// LS007: the product says who is in the session; each participant's stream id is computed once from its id.
TEST(LiveSessionTest, TheProductAdmitsAndRemovesItsParticipants) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession session("session:1", engine, policy);
  const LiveParticipant& bob = session.Admit("account:bob");
  EXPECT_EQ(bob.Id(), "account:bob");
  EXPECT_EQ(bob.StreamId(), PublisherStreamIdForIdentity("account:bob"));
  EXPECT_EQ(bob.Role(), LiveRole::PublisherAndSubscriber);
  (void)session.Admit("account:carol");
  EXPECT_EQ(&session.Admit("account:bob"), &bob) << "admitted again: the same participant";
  ASSERT_EQ(session.Participants().CountInSession(), 2u);
  EXPECT_EQ(session.Participants().FindByStream(PublisherStreamIdForIdentity("account:carol"))->Id(), "account:carol");

  session.Remove("account:carol"); // never watched: gone at once
  EXPECT_EQ(session.Find("account:carol"), nullptr);
  EXPECT_EQ(session.Participants().CountInSession(), 1u);
}

// V067 keeps its timing: someone removed while their clock runs stays, departed, until the step reports them left; the
// table takes each step whole (its writer applies it: the session).
TEST(LiveSessionTest, ARemovedParticipantWhoseClockRunsStaysUntilTheStepSaysLeft) {
  const FakeLivePolicy policy = Policy();
  ParticipantLivenessWatch watch(policy.liveness);
  LiveParticipants people;
  (void)people.Admit("account:bob", LiveRole::PublisherAndSubscriber);
  ParticipantLivenessSample sample;
  sample.our_media_live = true;
  sample.now_ms = 1'000;
  sample.peers = {{"account:bob", 900, people.Find("account:bob")->Clock()}};
  people.ApplyLivenessStep(watch.Step(sample));
  ASSERT_TRUE(people.Find("account:bob")->Clock().watched) << "the step's clock written back";

  people.Remove("account:bob");
  ASSERT_NE(people.Find("account:bob"), nullptr) << "departed, its leave still to report";
  EXPECT_FALSE(people.Find("account:bob")->InSession());
  EXPECT_TRUE(people.InSession().empty());
  ASSERT_EQ(people.Departed().size(), 1u);
  sample.now_ms = 2'000;
  sample.peers.clear();
  sample.departed = {{"account:bob", 0, people.Departed().front()->Clock()}};
  const ParticipantLivenessStep left = watch.Step(sample);
  EXPECT_EQ(left.left, std::vector<std::string>{"account:bob"});
  people.ApplyLivenessStep(left);
  EXPECT_EQ(people.Find("account:bob"), nullptr) << "said: gone from the table";

  EXPECT_FALSE(people.Admit("account:bob", LiveRole::PublisherAndSubscriber).Clock().watched)
      << "a rejoin counts afresh";
}

// S5c: the engine's start for a path holds the device's media claim; the pair link goes only while the session holds it.
TEST(LiveSessionTest, TheEngineStartsForAPathUnderTheDevicesClaim) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveMediaClaim claim;
  LiveSession mine("session:1", engine, policy);
  LiveSession other("session:2", engine, policy);
  mine.SetMediaClaim(&claim);
  other.SetMediaClaim(&claim);

  ASSERT_TRUE(mine.StartEngineFor(LivePathKind::RelaySeat, {}));
  EXPECT_TRUE(claim.IsBound("session:1"));
  EXPECT_TRUE(mine.Engine()->RunsOn(LivePathKind::RelaySeat));
  LiveMediaClaim::Token token;
  ASSERT_TRUE(mine.MayHandOffPair(&token)) << "Pair → Relay: the session holds the claim";
  EXPECT_EQ(token.session_id, "session:1");

  other.HoldMediaClaim(); // another session takes the device's media
  EXPECT_FALSE(mine.MayHandOffPair(&token)) << "the pair link is not this session's to drop now";
}

// S5c: the session holds its paths; the product opens each on what it lends and closes it before it lets go of that.
TEST(LiveSessionTest, TheSessionHoldsTheRelayPathItsProductOpens) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession session("session:1", engine, policy);
  live_testing::FakeLiveSignals signals;
  live_testing::LiveManualClock clock;
  std::optional<Roe<void>> refused;
  session.TakeSeat({}, [&](Roe<void> r) { refused = std::move(r); });
  ASSERT_TRUE(refused.has_value());
  EXPECT_FALSE(*refused) << "no relay path open: no seat to take";

  LiveRelayPathSpec spec;
  spec.frame_context = "frames|session:1";
  spec.seat_ports = []() { return mesh::MediaRelayReachPorts{}; };
  spec.signals = &signals;
  spec.clock = &clock;
  LiveRelayPath& path = session.OpenRelayPath(std::move(spec));
  EXPECT_EQ(session.RelayPath(), &path);
  ASSERT_NE(session.RelaySeat(), nullptr);
  ASSERT_NE(session.FrameChannel(), nullptr);
  const std::weak_ptr<LiveFrameChannel> channel = session.FrameChannel();
  session.CloseRelayPath();
  EXPECT_EQ(session.RelayPath(), nullptr);
  EXPECT_EQ(session.RelaySeat(), nullptr);
  EXPECT_TRUE(channel.expired()) << "nothing else held the channel";
}

// MC005 2: someone the product takes out before liveness watched them loses their stream at once (no step will report
// their leave); the session's set decides what is heard.
TEST(LiveSessionTest, AnUnwatchedParticipantsStreamGoesWithTheirRemoval) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession session("session:1", engine, policy);
  live_testing::FakeLiveSignals signals;
  live_testing::LiveManualClock clock;
  LiveRelayPathSpec spec;
  spec.frame_context = "frames|session:1";
  spec.seat_ports = []() { return mesh::MediaRelayReachPorts{}; };
  spec.signals = &signals;
  spec.clock = &clock;
  (void)session.OpenRelayPath(std::move(spec));
  const uint32_t bob = PublisherStreamIdForIdentity("account:bob");
  (void)session.Admit("account:bob");
  session.FrameChannel()->AddRemoteStream(bob); // subscribed, as the seat does

  session.Remove("account:bob");
  const std::vector<uint32_t> streams = session.FrameChannel()->RemoteStreams();
  EXPECT_EQ(std::count(streams.begin(), streams.end(), bob), 0) << "not heard after their removal";

  (void)session.Admit("account:carol");
  session.FrameChannel()->AddRemoteStream(PublisherStreamIdForIdentity("account:carol"));
  session.Remove("account:bob"); // told again: nothing more, and nobody else's stream goes
  EXPECT_EQ(session.FrameChannel()->RemoteStreams(),
            std::vector<uint32_t>{PublisherStreamIdForIdentity("account:carol")});
  session.CloseRelayPath();
}

// A caller names the one it removes by their own entry's id (CallMedia::SetParticipants does): the removal frees that
// entry, and their stream still goes (v0.27.0 read the freed id, ASan: heap-use-after-free).
TEST(LiveSessionTest, ARemovalNamedByTheParticipantsOwnIdDropsTheirStream) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession session("session:1", engine, policy);
  live_testing::FakeLiveSignals signals;
  live_testing::LiveManualClock clock;
  LiveRelayPathSpec spec;
  spec.frame_context = "frames|session:1";
  spec.seat_ports = []() { return mesh::MediaRelayReachPorts{}; };
  spec.signals = &signals;
  spec.clock = &clock;
  (void)session.OpenRelayPath(std::move(spec));
  const std::string bob = "account:bob-with-an-id-longer-than-a-short-string";
  (void)session.Admit(bob);
  session.FrameChannel()->AddRemoteStream(PublisherStreamIdForIdentity(bob));

  const std::vector<const LiveParticipant*> in = session.Participants().InSession();
  ASSERT_EQ(in.size(), 1u);
  session.Remove(in.front()->Id());

  EXPECT_TRUE(session.FrameChannel()->RemoteStreams().empty()) << "not heard after their removal";
  EXPECT_TRUE(session.Participants().InSession().empty());
  session.CloseRelayPath();
}

// The data track (traffic-classes TC009): what it finds goes up as the session's events — a message, and, once its
// lifetime passed, one given up — and the session arms its own wake through the outbox (the product answers
// DataWake with OnDataWake).
TEST(LiveSessionTest, TheDataTrackSpeaksThroughTheOutboxAndArmsItsOwnWake) {
  FakeSessionEngine engine;
  const FakeLivePolicy policy = Policy();
  LiveSession session("session:data", engine, policy);
  std::vector<LiveEvent> events;
  std::vector<std::chrono::milliseconds> armed;
  OwnerOutbox<LiveEvent>::Sink sink;
  sink.emit = [&events](LiveEvent event) { events.push_back(std::move(event)); };
  sink.after = [&armed](const std::chrono::milliseconds delay, LiveEvent event) {
    armed.push_back(delay);
    (void)event;
    return OwnerExecutor::TimerId{armed.size()};
  };
  sink.cancel = [](OwnerExecutor::TimerId) {};
  session.SetOutbox(OwnerOutbox<LiveEvent>(std::move(sink)));
  live_testing::LiveManualClock clock(5'000);
  session.SetDataClock(&clock);
  session.EnableDataChannel(0);

  const std::vector<uint8_t> hi{'h', 'i'};
  ASSERT_TRUE(session.Data()->OnFrame(LiveDataVia::Pair, 9, 0, 0xA1, 1, EncodeLiveDataPayload(400, hi), 0));
  ASSERT_TRUE(session.Data()->OnFrame(LiveDataVia::Pair, 9, 0, 0xA1, 3, EncodeLiveDataPayload(400, hi), 0)); // 2 lost
  ASSERT_EQ(events.size(), 3u) << "two messages, and a wake for the gap";
  ASSERT_TRUE(std::holds_alternative<live_event::DataMessage>(events[0]));
  EXPECT_EQ(std::get<live_event::DataMessage>(events[0]).message.stream_id, 9u);
  EXPECT_EQ(std::get<live_event::DataMessage>(events[0]).message.message, hi);
  EXPECT_TRUE(std::holds_alternative<live_event::DataMessage>(events[1]));
  EXPECT_TRUE(std::holds_alternative<live_event::DataWake>(events[2]));

  session.OnDataWake(); // the product's answer: a step now (no path to ask on), its next wake armed
  ASSERT_FALSE(armed.empty());
  EXPECT_EQ(armed.back(), std::chrono::milliseconds(20)) << "the gap's first ask, after the reorder wait";
  clock.Advance(401);
  events.clear();
  session.OnDataWake();
  ASSERT_EQ(events.size(), 1u);
  ASSERT_TRUE(std::holds_alternative<live_event::DataLost>(events[0]));
  EXPECT_EQ(std::get<live_event::DataLost>(events[0]).loss.seq, 2u);
}

} // namespace
} // namespace pp::live
