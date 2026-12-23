#include "calls/testing/call_stack_compose_support.h"
#include "core/types/NetworkChange.h"
#include "live/types/MediaSessionsOwner.h"
#include "calls/CallControlCodec.h"
#include "common/ValueJson.h"

#include <deque>
#include <tuple>
#include <string>
#include "calls/types/Names.h"

namespace pp::calls {
namespace {

using test::BuildStackSide;
using test::DestroyStackSide;
using test::DrainUntil;
using test::SoftStopStackSide;
using test::StackSide;
using test::StartCallNow;

class CallDualStackComposeTest : public ::testing::Test {
protected:
  void SetUp() override {
    EnsureSodiumInit();
    AppRuntime::Initialize(MediaSessionsManualRuntimeConfig());
    AppRuntime::InitializeUI();

    offer_.on_send = [this](const std::string&, const ThreadMessage& msg) { answer_inbox_.push_back(msg); };
    answer_.on_send = [this](const std::string&, const ThreadMessage& msg) { offer_inbox_.push_back(msg); };
    BuildStackSide(offer_, "offer", 0xa0);
    BuildStackSide(answer_, "answer", 0xb0);

    // Each side treats the other as already connected for EnsurePeerReachable.
    offer_.dial->connected[answer_.local_identity] = true;
    offer_.dial->endpoints[answer_.local_identity] = "/ip4/127.0.0.1/udp/47101/adp/2/p2p/12D3KooWAnswer";
    answer_.dial->connected[offer_.local_identity] = true;
    answer_.dial->endpoints[offer_.local_identity] = "/ip4/127.0.0.1/udp/47100/adp/2/p2p/12D3KooWOffer";

    // Answerer reverse-dial arms offerer inbound (product: stream lands on offerer before dial).
    answer_.transport->peer_inbound = [this](LivePairConnectParams params) {
      if (!offer_.transport || !offer_.transport->inbound.Installed()) {
        return;
      }
      // As on the wire: the offerer's inbound hello names the dialer (the answerer), not itself.
      params.peer_key = answer_.local_identity;
      // Leg coordinator marks the accepting transport active before invoking the handler.
      offer_.transport->active = true;
      offer_.transport->active_params = params;
      offer_.transport->inbound.DeliverThen(std::move(params), [this](LivePairConnectParams, LivePairCallbacks cbs) {
        offer_inbound_cbs_ = cbs;
        if (cbs.on_connected) {
          cbs.on_connected();
        }
        // The answerer's first frame: the leg hands over only frames that opened under the call's key (V070 3). A
        // released caller (the lab's replay) takes no frame as an accept.
        if (cbs.on_media && !released_offerer_) {
          cbs.on_media(0, LiveFrameInfo{}, std::vector<uint8_t>{0});
        }
      });
    };
  }

  /** V070 3: the answerer's notes reach the offerer's inbound leg (a callee of this version). */
  void CarryNotesToOffer() {
    answer_.transport->send_note = [this](const std::string&, const std::vector<uint8_t>& note) -> Roe<void> {
      if (!offer_inbound_cbs_.on_note) {
        return Error("no leg");
      }
      offer_inbound_cbs_.on_note(note);
      return {};
    };
  }

  LivePairCallbacks offer_inbound_cbs_;
  /** V070 lab: the offerer replays a released caller — its leg's frames and notes are no accept to it. */
  bool released_offerer_ = false;

  /** Start a 1:1 call from the offerer to the answerer and deliver its invite. */
  std::string PlaceAndRing(const std::string& thread_id) {
    Thread thread;
    thread.id = thread_id;
    thread.kind = ThreadKind::Direct;
    thread.title = "Answer";
    thread.updated_at = util::NowUnixMs();
    EXPECT_TRUE(offer_.store->UpsertThread(thread));
    auto started = StartCallNow(*offer_.ui, thread.id, false, {answer_.local_identity});
    EXPECT_TRUE(started) << (started ? "" : started.error().message);
    PumpWire();
    auto pending = answer_.ui->TopPendingInvite();
    EXPECT_TRUE(pending && pending->has_value());
    return started ? started->call_id : std::string{};
  }

  /** The answerer accepts with the relay's CallAccept to the offerer held; true once the answerer is in the call. */
  void AcceptHoldingTheRelaysAccept(const std::string& call_id) {
    hold_accepts_to_offer_ = true;
    answer_.ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
    answer_.ui->Apply(CallLifecycleEvent::AcceptClicked, call_id);
    DrainUntil([&]() {
      PumpWire();
      return answer_.ui->Phase() == CallPhase::InCall && !held_to_offer_.empty();
    });
  }

  void ReleaseHeldAccepts() {
    hold_accepts_to_offer_ = false;
    for (auto& msg : held_to_offer_) {
      offer_inbox_.push_back(std::move(msg));
    }
    held_to_offer_.clear();
  }

  void TearDown() override {
    // Soft-stop stacks first, then join AppRuntime before destroying stores — DrainWorkersThenUI alone does not wait
    // for every pool thread.
    SoftStopStackSide(offer_);
    SoftStopStackSide(answer_);
    AppRuntime::ShutdownUI();
    AppRuntime::Shutdown();
    DestroyStackSide(offer_);
    DestroyStackSide(answer_);
  }

  static const LiveCall* Live(StackSide& side, const std::string& call_id) {
    return side.stack->Calls() ? side.stack->Device()->Live().Find(call_id) : nullptr;
  }
  static void ExpectLive(StackSide& side, const std::string& call_id, const LiveCallState state,
                         const LiveCallEndReason reason, const char* who) {
    const LiveCall* call = Live(side, call_id);
    ASSERT_NE(call, nullptr) << who;
    EXPECT_EQ(call->State(), state) << who << " state=" << LiveCallStateName(call->State());
    EXPECT_EQ(call->EndReason(), reason) << who << " reason=" << LiveCallEndReasonName(call->EndReason());
  }

  /** Deliver queued call-control between the two stacks; drain UI between hops. */
  void PumpWire(int rounds = 8) {
    for (int r = 0; r < rounds; ++r) {
      bool moved = false;
      while (!answer_inbox_.empty()) {
        ThreadMessage msg = answer_inbox_.front();
        answer_inbox_.pop_front();
        if (hold_invites_to_answer_ && msg.payload_json.find("call_invite") != std::string::npos) {
          held_invites_to_answer_.push_back(std::move(msg)); // a relay that has not delivered it yet
          continue;
        }
        if (hold_to_answer_ && hold_to_answer_(msg)) {
          held_to_answer_any_.push_back(std::move(msg));
          continue;
        }
        ASSERT_TRUE(answer_.Deliver(msg, offer_.local_identity));
        moved = true;
      }
      while (!offer_inbox_.empty()) {
        ThreadMessage msg = offer_inbox_.front();
        offer_inbox_.pop_front();
        if (hold_invites_to_offer_ && msg.payload_json.find("call_invite") != std::string::npos) {
          held_invites_to_offer_.push_back(std::move(msg));
          continue;
        }
        if (hold_accepts_to_offer_ && msg.payload_json.find("call_accept") != std::string::npos) {
          held_to_offer_.push_back(std::move(msg)); // a relay that has not delivered it yet
          continue;
        }
        if (hold_to_offer_ && hold_to_offer_(msg)) {
          held_to_offer_any_.push_back(std::move(msg));
          continue;
        }
        ASSERT_TRUE(offer_.Deliver(msg, answer_.local_identity));
        moved = true;
      }
      AppRuntime::RunUIAndOwnerTasks();
      if (!moved) {
        break;
      }
    }
  }

  /** Offer StartCall → Answer Accept → both InCall. Leaves call active. */
  std::string RunOfferAnswerToInCall(const std::string& thread_id) {
    auto started = StartCallNow(*offer_.ui, thread_id, false, {answer_.local_identity});
    EXPECT_TRUE(started) << (started ? "" : started.error().message);
    if (!started) {
      return {};
    }
    const std::string call_id = started->call_id;

    auto key = offer_.stack->MediaKeys()->LoadEpochKey(call_id, 1);
    EXPECT_TRUE(key && key->has_value());
    if (!key || !key->has_value()) {
      return {};
    }
    EXPECT_TRUE(answer_.stack->MediaKeys()->PutEpochKey(call_id, 1, **key));

    PumpWire();
    auto pending = answer_.ui->TopPendingInvite();
    EXPECT_TRUE(pending && pending->has_value()) << "invite should land on answerer";
    if (!pending || !pending->has_value()) {
      return {};
    }

    answer_.ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
    answer_.ui->Apply(CallLifecycleEvent::AcceptClicked, call_id);

    DrainUntil([&]() {
      PumpWire();
      const bool answer_ok =
          answer_.stack->Engine() && answer_.stack->Engine()->IsActive() && answer_.ui->Phase() == CallPhase::InCall;
      const bool offer_ok =
          offer_.stack->Engine() && offer_.stack->Engine()->IsActive() && offer_.ui->Phase() == CallPhase::InCall;
      return answer_ok && offer_ok;
    });
    EXPECT_EQ(answer_.ui->Phase(), CallPhase::InCall);
    EXPECT_EQ(offer_.ui->Phase(), CallPhase::InCall);
    return call_id;
  }

  void FinishAnswerLeaveExpectBothIdle(const std::string& call_id) {
    answer_.ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
    // Product: answer Leave → CallLeave/CallEnded on wire → offer EndCallLocal → RemoteEnded.
    // Do not chrome-heal with offer LeaveClicked — that masked the missing RemoteEnded wire.
    DrainUntil([&]() {
      PumpWire();
      const bool answer_idle = answer_.ui->Phase() == CallPhase::Idle && !answer_.stack->HasActiveLocalCall();
      const bool offer_idle = offer_.ui->Phase() == CallPhase::Idle && !offer_.stack->HasActiveLocalCall();
      return answer_idle && offer_idle;
    });
    EXPECT_EQ(answer_.ui->Phase(), CallPhase::Idle);
    EXPECT_EQ(offer_.ui->Phase(), CallPhase::Idle) << "offerer must Idle on remote Leave without local LeaveClicked";
    EXPECT_FALSE(answer_.stack->HasActiveLocalCall());
    EXPECT_FALSE(offer_.stack->HasActiveLocalCall());
    offer_inbox_.clear();
    answer_inbox_.clear();
  }

  void FinishOfferLeaveExpectBothIdle(const std::string& call_id) {
    offer_.ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
    // Symmetric: offerer Leave must Idle answerer without answer LeaveClicked.
    DrainUntil([&]() {
      PumpWire();
      const bool answer_idle = answer_.ui->Phase() == CallPhase::Idle && !answer_.stack->HasActiveLocalCall();
      const bool offer_idle = offer_.ui->Phase() == CallPhase::Idle && !offer_.stack->HasActiveLocalCall();
      return answer_idle && offer_idle;
    });
    EXPECT_EQ(offer_.ui->Phase(), CallPhase::Idle);
    EXPECT_EQ(answer_.ui->Phase(), CallPhase::Idle) << "answerer must Idle on remote Leave without local LeaveClicked";
    EXPECT_FALSE(answer_.stack->HasActiveLocalCall());
    EXPECT_FALSE(offer_.stack->HasActiveLocalCall());
    offer_inbox_.clear();
    answer_inbox_.clear();
  }

  /** Offer StartCall → Answer Accept → both InCall → Answer Leave → both Idle (no offer heal). */
  std::string RunOfferAnswerInCallLeave(const std::string& thread_id) {
    const std::string call_id = RunOfferAnswerToInCall(thread_id);
    if (call_id.empty()) {
      return {};
    }
    FinishAnswerLeaveExpectBothIdle(call_id);
    return call_id;
  }

  StackSide offer_;
  StackSide answer_;
  std::deque<ThreadMessage> offer_inbox_;
  std::deque<ThreadMessage> answer_inbox_;
  /** B30: hold CallAccepts on their way to the offerer (late relay). */
  bool hold_accepts_to_offer_ = false;
  std::deque<ThreadMessage> held_to_offer_;
  bool hold_invites_to_offer_ = false;
  bool hold_invites_to_answer_ = false;
  std::deque<ThreadMessage> held_invites_to_offer_;
  std::deque<ThreadMessage> held_invites_to_answer_;
  /** Any message to that side the predicate picks waits (a relay delivering out of order) until Released. */
  std::function<bool(const ThreadMessage&)> hold_to_offer_;
  std::function<bool(const ThreadMessage&)> hold_to_answer_;
  std::deque<ThreadMessage> held_to_offer_any_;
  std::deque<ThreadMessage> held_to_answer_any_;

  /** What was held goes on its way now, ahead of anything queued since, in the order it was sent. */
  void ReleaseHeld() {
    hold_to_offer_ = {};
    hold_to_answer_ = {};
    offer_inbox_.insert(offer_inbox_.begin(), held_to_offer_any_.begin(), held_to_offer_any_.end());
    answer_inbox_.insert(answer_inbox_.begin(), held_to_answer_any_.begin(), held_to_answer_any_.end());
    held_to_offer_any_.clear();
    held_to_answer_any_.clear();
  }

  static bool IsCallEnd(const ThreadMessage& msg) {
    return msg.payload_json.find("call_leave") != std::string::npos ||
           msg.payload_json.find("call_ended") != std::string::npos;
  }

  /** The other side's key for `call_id` (the tests' stand-in for the wrapped key). */
  static void ShareKey(StackSide& from, StackSide& to, const std::string& call_id) {
    auto key = from.stack->MediaKeys()->LoadEpochKey(call_id, 1);
    ASSERT_TRUE(key && key->has_value());
    ASSERT_TRUE(to.stack->MediaKeys()->PutEpochKey(call_id, 1, **key));
  }

  /**
   * As LS009 change 1 has it: a 1:1 call the offerer placed and the answerer
   * answered whose media failed on both sides (the path never came up). Each side ends it (MediaUnavailable) and tells
   * the other. `hold_leaves`: those leaves are held until ReleaseHeld (the redial races).
   */
  std::string BothFailed(const std::string& thread_id, const bool hold_leaves = false) {
    if (hold_leaves) {
      hold_to_offer_ = IsCallEnd;
      hold_to_answer_ = IsCallEnd;
    }
    offer_.transport->fail_connects = true;
    answer_.transport->fail_connects = true;
    auto started = StartCallNow(*offer_.ui, thread_id, false, {answer_.local_identity});
    EXPECT_TRUE(started) << (started ? "" : started.error().message);
    if (!started) {
      return {};
    }
    const std::string call_id = started->call_id;
    ShareKey(offer_, answer_, call_id);
    PumpWire();
    answer_.ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
    answer_.ui->Apply(CallLifecycleEvent::AcceptClicked, call_id);
    DrainUntil([&]() {
      PumpWire();
      return offer_.ui->Phase() != CallPhase::OutboundCalling && answer_.ui->Phase() != CallPhase::Accepting &&
             answer_.ui->Phase() != CallPhase::Ringing;
    });
    for (StackSide* side : {&offer_, &answer_}) {
      // What the call's 1:1 path reports when it gives up (unless its own connect failed already).
      side->stack->RunOnOwner([call_id](CallDevice& calls) {
        CallMedia* media = calls.CallMediaOf().Find(call_id);
        if (media && media->DirectIfBuilt()) {
          SessionEvent report{session_event::FromDirectPath{call_id, media->DirectSerial(),
                                                            direct_report::MediaFailed{call_id, LiveCallFailure{}}}};
          calls.Handle(report);
        }
      });
    }
    const auto ended = [&](StackSide& side) {
      const LiveCall* call = Live(side, call_id);
      return call && call->State() == LiveCallState::Ended;
    };
    DrainUntil([&]() {
      PumpWire();
      return ended(offer_) && ended(answer_);
    });
    EXPECT_TRUE(ended(offer_) && ended(answer_)) << "a 1:1 call whose media failed ends on both sides";
    offer_.transport->fail_connects = false;
    answer_.transport->fail_connects = false;
    return call_id;
  }

  /** "Call again" on `side`'s failed page: the failed call left, then the same person called (one owner queue). */
  std::string CallAgain(StackSide& side, StackSide& peer, const std::string& thread_id, const std::string& failed) {
    side.ui->Apply(CallLifecycleEvent::LeaveClicked, failed);
    auto started = StartCallNow(*side.ui, thread_id, false, {peer.local_identity});
    EXPECT_TRUE(started) << (started ? "" : started.error().message);
    if (!started) {
      return {};
    }
    ShareKey(side, peer, started->call_id);
    return started->call_id;
  }

  /** `side` answers the ring `call_id` (with a failed call still open, its presenter first ends that one). */
  void Answer(StackSide& side, const std::string& call_id) {
    side.ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
    side.ui->Apply(CallLifecycleEvent::AcceptClicked, call_id);
  }

  bool BothIn(const std::string& call_id) {
    return offer_.ui->Phase() == CallPhase::InCall && answer_.ui->Phase() == CallPhase::InCall &&
           offer_.ui->ActiveCallId() == call_id && answer_.ui->ActiveCallId() == call_id;
  }
};

TEST_F(CallDualStackComposeTest, OfferInviteAcceptInCallLeave) {
  // Product-shaped wire: Offer StartCall → Invite → Answer Accept → CallAccept → both media → Leave.
  Thread thread;
  // Windows: thread id is a directory name under threads/ — no ':' (illegal path char).
  thread.id = "thread-dual-dm";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));

  const std::string call_id = RunOfferAnswerInCallLeave(thread.id);
  ASSERT_FALSE(call_id.empty());
  EXPECT_GE(answer_.transport->connect_async_calls, 1);
  // Each side's LiveCall ended for its own reason: the answerer left, the offerer was left.
  ExpectLive(answer_, call_id, LiveCallState::Ended, LiveCallEndReason::LocalLeave, "answer");
  ExpectLive(offer_, call_id, LiveCallState::Ended, LiveCallEndReason::RemoteEnded, "offer");
}

/** The summary a side wrote, decoded (control type checked). */
std::optional<CallSummaryDetail> SummaryOf(const ThreadMessage& message) {
  auto payload = TryParseObject(message.payload_json);
  if (!payload || payload->getString("control_type") != std::optional<std::string>("call_summary")) {
    return std::nullopt;
  }
  auto detail = payload->getString("detail");
  if (!detail) {
    return std::nullopt;
  }
  auto decoded = CallControlCodec::DecodeSummary(*detail);
  return decoded ? std::optional<CallSummaryDetail>(*decoded) : std::nullopt;
}

TEST_F(CallDualStackComposeTest, TheStarterWritesOneSummaryIntoItsThread) {
  Thread thread;
  thread.id = "thread-dual-summary";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));

  const std::string call_id = RunOfferAnswerInCallLeave(thread.id);
  ASSERT_FALSE(call_id.empty());
  ASSERT_EQ(offer_.summaries.size(), 1u) << "one line per call, by its starter";
  EXPECT_EQ(offer_.summaries.front().thread_id, thread.id);
  const auto summary = SummaryOf(offer_.summaries.front());
  ASSERT_TRUE(summary);
  EXPECT_EQ(summary->call_id, call_id);
  EXPECT_EQ(summary->outcome, CallOutcome::Completed);
  EXPECT_TRUE(summary->duration_ms.has_value());
  EXPECT_FALSE(summary->group);
  EXPECT_FALSE(offer_.summary_wakes.front()) << "a call the callee took is no news to it: no push";
  EXPECT_TRUE(answer_.summaries.empty()) << "the invitee reads the starter's summary";
}

TEST_F(CallDualStackComposeTest, TheCalleeFilesTheCallUnderItsOwnDm) {
  Thread thread;
  thread.id = "thread-dual-callee";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));
  auto started = StartCallNow(*offer_.ui, thread.id, false, {answer_.local_identity});
  ASSERT_TRUE(started) << started.error().message;
  PumpWire();
  auto pending = answer_.ui->TopPendingInvite();
  ASSERT_TRUE(pending && pending->has_value());
  EXPECT_EQ((*pending)->origin_thread_id, std::optional<std::string>("dm:" + offer_.local_identity))
      << "not the caller's thread id: that one means nothing here";
}

TEST_F(CallDualStackComposeTest, HangingUpBeforeAnAnswerIsSummarizedAsCancelled) {
  Thread thread;
  thread.id = "thread-dual-cancel";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));
  auto started = StartCallNow(*offer_.ui, thread.id, false, {answer_.local_identity});
  ASSERT_TRUE(started) << started.error().message;
  PumpWire();
  offer_.ui->Apply(CallLifecycleEvent::LeaveClicked, started->call_id);
  DrainUntil([&]() {
    PumpWire();
    return !offer_.stack->HasActiveLocalCall();
  });
  ASSERT_EQ(offer_.summaries.size(), 1u);
  const auto summary = SummaryOf(offer_.summaries.front());
  ASSERT_TRUE(summary);
  EXPECT_EQ(summary->outcome, CallOutcome::Cancelled) << "rang, nobody answered: the callee missed it";
  EXPECT_FALSE(summary->duration_ms.has_value()) << "ringing is not talk time";
  EXPECT_TRUE(offer_.summary_wakes.front()) << "a missed call wakes the callee, as its chat counts it news";
}

/** A direct thread on `side` for the other side's account. */
Thread DmOn(StackSide& side, const std::string& id) {
  Thread thread;
  thread.id = id;
  thread.kind = ThreadKind::Direct;
  thread.title = "Peer";
  thread.updated_at = util::NowUnixMs();
  EXPECT_TRUE(side.store->UpsertThread(thread));
  return thread;
}

TEST_F(CallDualStackComposeTest, ARedialStormEndsInOneCallThatConnects) {
  // Couldn't get through, so: call, hang up, call again — five times in a few seconds.
  const Thread thread = DmOn(offer_, "thread-dual-redial");
  std::string last_call;
  for (int attempt = 0; attempt < 5; ++attempt) {
    auto started = StartCallNow(*offer_.ui, thread.id, false, {answer_.local_identity});
    ASSERT_TRUE(started) << "attempt " << attempt << ": " << started.error().message;
    last_call = started->call_id;
    auto key = offer_.stack->MediaKeys()->LoadEpochKey(last_call, 1);
    ASSERT_TRUE(key && key->has_value());
    ASSERT_TRUE(answer_.stack->MediaKeys()->PutEpochKey(last_call, 1, **key));
    PumpWire(2);
    if (attempt < 4) {
      offer_.ui->Apply(CallLifecycleEvent::LeaveClicked, last_call);
      PumpWire(2);
    }
  }
  PumpWire();
  auto pending = answer_.ui->TopPendingInvite();
  ASSERT_TRUE(pending && pending->has_value()) << "the last call rings";
  EXPECT_EQ((*pending)->call_id, last_call) << "not a stale one from the storm";
  answer_.ui->Apply(CallLifecycleEvent::InviteSeen, last_call);
  answer_.ui->Apply(CallLifecycleEvent::AcceptClicked, last_call);
  DrainUntil([&]() {
    PumpWire();
    return answer_.ui->Phase() == CallPhase::InCall && offer_.ui->Phase() == CallPhase::InCall;
  });
  EXPECT_EQ(answer_.ui->Phase(), CallPhase::InCall);
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::InCall);
  FinishAnswerLeaveExpectBothIdle(last_call);
  pending = answer_.ui->TopPendingInvite();
  EXPECT_TRUE(!pending || !pending->has_value()) << "nothing left ringing after the storm";
}

TEST_F(CallDualStackComposeTest, CallingEachOtherAtOnceMergesIntoOneCall) {
  // Both press Call before either invite lands. Each side keeps the lower call id: the side whose
  // call lost answers the winner and drops its own. No ring, no tap — one call.
  const Thread offer_thread = DmOn(offer_, "thread-dual-glare-a");
  const Thread answer_thread = DmOn(answer_, "thread-dual-glare-b");
  auto from_offer = StartCallNow(*offer_.ui, offer_thread.id, false, {answer_.local_identity});
  auto from_answer = StartCallNow(*answer_.ui, answer_thread.id, false, {offer_.local_identity});
  ASSERT_TRUE(from_offer) << from_offer.error().message;
  ASSERT_TRUE(from_answer) << from_answer.error().message;
  for (const auto& [call, from, to] :
       {std::tuple{from_offer->call_id, &offer_, &answer_}, std::tuple{from_answer->call_id, &answer_, &offer_}}) {
    auto key = from->stack->MediaKeys()->LoadEpochKey(call, 1);
    ASSERT_TRUE(key && key->has_value());
    ASSERT_TRUE(to->stack->MediaKeys()->PutEpochKey(call, 1, **key));
  }
  const std::string winner = std::min(from_offer->call_id, from_answer->call_id);
  DrainUntil([&]() {
    PumpWire();
    return answer_.ui->Phase() == CallPhase::InCall && offer_.ui->Phase() == CallPhase::InCall;
  });
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::InCall) << "offer side";
  EXPECT_EQ(answer_.ui->Phase(), CallPhase::InCall) << "answer side";
  EXPECT_EQ(offer_.ui->ActiveCallId(), winner);
  EXPECT_EQ(answer_.ui->ActiveCallId(), winner);
  for (StackSide* side : {&offer_, &answer_}) {
    auto pending = side->ui->TopPendingInvite();
    EXPECT_TRUE(pending && !pending->has_value()) << "nothing rings";
  }
}

// Both press Call; the winner's invite lands first, so the loser answers it and drops its own call (Merged). The
// loser's invite reaches the winner only after — a relay that delivers late. It must not ring over the merged call:
// answering it ended the call both were in and joined one the loser had already left (app lab
// calling_each_other_at_once, 2026-11-11).
TEST_F(CallDualStackComposeTest, TheLosingInviteThatLandsAfterTheMergeDoesNotRing) {
  const Thread offer_thread = DmOn(offer_, "thread-dual-glare-late-a");
  const Thread answer_thread = DmOn(answer_, "thread-dual-glare-late-b");
  auto from_offer = StartCallNow(*offer_.ui, offer_thread.id, false, {answer_.local_identity});
  auto from_answer = StartCallNow(*answer_.ui, answer_thread.id, false, {offer_.local_identity});
  ASSERT_TRUE(from_offer && from_answer);
  for (const auto& [call, from, to] :
       {std::tuple{from_offer->call_id, &offer_, &answer_}, std::tuple{from_answer->call_id, &answer_, &offer_}}) {
    auto key = from->stack->MediaKeys()->LoadEpochKey(call, 1);
    ASSERT_TRUE(key && key->has_value());
    ASSERT_TRUE(to->stack->MediaKeys()->PutEpochKey(call, 1, **key));
  }
  const bool offer_wins = from_offer->call_id < from_answer->call_id;
  const std::string winner = offer_wins ? from_offer->call_id : from_answer->call_id;
  StackSide& winning = offer_wins ? offer_ : answer_;
  // The loser's invite to the winner waits.
  (offer_wins ? hold_invites_to_offer_ : hold_invites_to_answer_) = true;
  DrainUntil([&]() {
    PumpWire();
    return answer_.ui->Phase() == CallPhase::InCall && offer_.ui->Phase() == CallPhase::InCall;
  });
  ASSERT_EQ(offer_.ui->ActiveCallId(), winner);
  ASSERT_EQ(answer_.ui->ActiveCallId(), winner);

  auto& held = offer_wins ? held_invites_to_offer_ : held_invites_to_answer_;
  ASSERT_FALSE(held.empty()) << "the losing invite was held";
  (offer_wins ? hold_invites_to_offer_ : hold_invites_to_answer_) = false;
  StackSide& losing = offer_wins ? answer_ : offer_;
  for (auto& msg : held) {
    ASSERT_TRUE(winning.Deliver(msg, losing.local_identity));
  }
  held.clear();
  PumpWire();

  auto pending = winning.ui->TopPendingInvite();
  EXPECT_TRUE(pending && !pending->has_value()) << "the merged-away call does not ring";
  EXPECT_EQ(winning.ui->Phase(), CallPhase::InCall);
  EXPECT_EQ(winning.ui->ActiveCallId(), winner) << "still in the call both joined";
}

TEST_F(CallDualStackComposeTest, CallingBackWhileTheirCallRingsAnswersIt) {
  const Thread offer_thread = DmOn(offer_, "thread-dual-callback-a");
  const Thread answer_thread = DmOn(answer_, "thread-dual-callback-b");
  auto placed = StartCallNow(*offer_.ui, offer_thread.id, false, {answer_.local_identity});
  ASSERT_TRUE(placed) << placed.error().message;
  auto key = offer_.stack->MediaKeys()->LoadEpochKey(placed->call_id, 1);
  ASSERT_TRUE(key && key->has_value());
  ASSERT_TRUE(answer_.stack->MediaKeys()->PutEpochKey(placed->call_id, 1, **key));
  DrainUntil([&]() {
    PumpWire();
    auto pending = answer_.ui->TopPendingInvite();
    return pending && pending->has_value();
  });
  auto called_back = StartCallNow(*answer_.ui, answer_thread.id, false, {offer_.local_identity});
  ASSERT_TRUE(called_back) << called_back.error().message;
  EXPECT_EQ(called_back->call_id, placed->call_id) << "calling back is answering";
  DrainUntil([&]() {
    PumpWire();
    return answer_.ui->Phase() == CallPhase::InCall && offer_.ui->Phase() == CallPhase::InCall;
  });
  EXPECT_EQ(offer_.ui->ActiveCallId(), placed->call_id);
  EXPECT_EQ(answer_.ui->ActiveCallId(), placed->call_id);
}

// H012 / H011 over call-control: a signaled punch runs offer → answer → both bursts, and our R1
// reaches the peer's late reserve.
TEST_F(CallDualStackComposeTest, BuildingSessionsAgainKeepsACallAlreadyRinging) {
  // The invite reaches the answerer over the relay before its mesh is up; when the mesh came up the
  // hub built the call sessions again, which dropped the ringing call (state and all).
  Thread thread;
  thread.id = "thread-dual-rebuild";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));
  auto started = StartCallNow(*offer_.ui, thread.id, false, {answer_.local_identity});
  ASSERT_TRUE(started) << started.error().message;
  const std::string call_id = started->call_id;
  auto key = offer_.stack->MediaKeys()->LoadEpochKey(call_id, 1);
  ASSERT_TRUE(key && key->has_value());
  ASSERT_TRUE(answer_.stack->MediaKeys()->PutEpochKey(call_id, 1, **key));
  PumpWire();
  auto pending = answer_.ui->TopPendingInvite();
  ASSERT_TRUE(pending && pending->has_value()) << "invite should land on answerer";

  answer_.stack->BuildSessions(answer_.deps);
  AppRuntime::RunUIAndOwnerTasks();

  pending = answer_.ui->TopPendingInvite();
  ASSERT_TRUE(pending && pending->has_value()) << "the ringing call survives";
  EXPECT_EQ((*pending)->call_id, call_id);

  answer_.ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
  answer_.ui->Apply(CallLifecycleEvent::AcceptClicked, call_id);
  DrainUntil([&]() {
    PumpWire();
    return answer_.ui->Phase() == CallPhase::InCall && offer_.ui->Phase() == CallPhase::InCall;
  });
  EXPECT_EQ(answer_.ui->Phase(), CallPhase::InCall);
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::InCall);
  FinishAnswerLeaveExpectBothIdle(call_id);
}

TEST_F(CallDualStackComposeTest, ReachSignalsTravelOverCallControl) {
  Thread thread;
  thread.id = "thread-dual-reach";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));
  const std::string call_id = RunOfferAnswerToInCall(thread.id);
  ASSERT_FALSE(call_id.empty());

  struct MeshFake {
    std::vector<std::string> candidates;
    std::vector<std::vector<std::string>> bursts;
    std::vector<std::string> preferred;
  };
  MeshFake offer_mesh{{"/ip4/1.1.1.1/udp/1"}, {}, {}};
  MeshFake answer_mesh{{"/ip4/2.2.2.2/udp/2"}, {}, {}};
  for (auto [side, fake] : {std::pair{&offer_, &offer_mesh}, std::pair{&answer_, &answer_mesh}}) {
    CallReachSignals::MeshPorts ports;
    ports.local_punch_addrs = [fake]() { return fake->candidates; };
    ports.punch_burst = [fake](const std::vector<std::string>& addrs, int, std::function<void(Roe<void>)> done) {
      fake->bursts.push_back(addrs);
      done(Roe<void>{});
    };
    ports.prefer_late_reserve = [fake](const std::string& r1) { fake->preferred.push_back(r1); };
    side->stack->Device()->ReachSignals().SetMeshPorts(std::move(ports));
  }

  std::optional<bool> punched;
  offer_.stack->Device()->ReachSignals().RequestSignalingPunch("12D3KooWAnswer", offer_mesh.candidates,
                                                               [&](Roe<void> r) { punched = static_cast<bool>(r); });
  PumpWire();
  ASSERT_EQ(answer_mesh.bursts.size(), 1u) << "the answer side bursts at the offer's candidates";
  EXPECT_EQ(answer_mesh.bursts[0], offer_mesh.candidates);
  ASSERT_EQ(offer_mesh.bursts.size(), 1u) << "the offer side bursts at the answer's candidates";
  EXPECT_EQ(offer_mesh.bursts[0], answer_mesh.candidates);
  ASSERT_TRUE(punched);
  EXPECT_TRUE(*punched);

  offer_.stack->Device()->ReachSignals().AnnounceCircuitR1("12D3KooWR1");
  PumpWire();
  EXPECT_EQ(answer_mesh.preferred, std::vector<std::string>{"12D3KooWR1"});
  FinishAnswerLeaveExpectBothIdle(call_id);
}

// V070 3: a callee of this version also sends its accept on the leg, under the call's key: the offerer has the answer
// (and its body) before the relay delivers it; the relay's copy then changes nothing.
TEST_F(CallDualStackComposeTest, TheCalleesAcceptOnItsLegIsTheAnswer) {
  Thread thread;
  thread.id = "thread-dual-leg-accept";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));
  CarryNotesToOffer();

  auto started = StartCallNow(*offer_.ui, thread.id, false, {answer_.local_identity});
  ASSERT_TRUE(started) << started.error().message;
  const std::string call_id = started->call_id;
  PumpWire();
  ASSERT_TRUE(answer_.ui->TopPendingInvite() && answer_.ui->TopPendingInvite()->has_value());
  EXPECT_EQ(answer_.transport->connect_async_calls, 0) << "no leg before the person accepts";
  EXPECT_EQ(answer_.transport->notes_sent, 0);

  hold_accepts_to_offer_ = true;
  answer_.ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
  answer_.ui->Apply(CallLifecycleEvent::AcceptClicked, call_id);
  DrainUntil([&]() {
    PumpWire();
    auto awaiting = offer_.stack->Reads()->AwaitingExplicitAnswerForCall(call_id);
    return offer_.ui->Phase() == CallPhase::InCall && answer_.ui->Phase() == CallPhase::InCall && awaiting &&
           !*awaiting;
  });
  ASSERT_FALSE(held_to_offer_.empty()) << "the relay's accept is still held";
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::InCall);
  EXPECT_GE(answer_.transport->notes_sent, 1);
  auto awaiting = offer_.stack->Reads()->AwaitingExplicitAnswerForCall(call_id);
  ASSERT_TRUE(awaiting);
  EXPECT_FALSE(*awaiting) << "the accept on the leg is the answer";

  hold_accepts_to_offer_ = false;
  for (auto& msg : held_to_offer_) {
    offer_inbox_.push_back(std::move(msg));
  }
  held_to_offer_.clear();
  PumpWire();
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::InCall);
  EXPECT_TRUE(offer_.stack->Engine()->IsActive());
  FinishAnswerLeaveExpectBothIdle(call_id);
}

// B30 (call-path-resilience k4), V070 3: the relay delivers CallAccept late (CN cellular: 11–58 s) while the
// answerer's leg reaches the offerer directly. Its first frame under the call's key stands in for the accept; the real
// one arriving later changes nothing. A callee without notes (a released one): the answer's body comes by message only.
TEST_F(CallDualStackComposeTest, AnswerersHelloActsAsAcceptWhenTheRelayAcceptIsLate) {
  Thread thread;
  thread.id = "thread-dual-late-accept";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));

  auto started = StartCallNow(*offer_.ui, thread.id, /*video=*/true, {answer_.local_identity});
  ASSERT_TRUE(started) << started.error().message;
  const std::string call_id = started->call_id;
  auto key = offer_.stack->MediaKeys()->LoadEpochKey(call_id, 1);
  ASSERT_TRUE(key && key->has_value());
  ASSERT_TRUE(answer_.stack->MediaKeys()->PutEpochKey(call_id, 1, **key));
  PumpWire();
  ASSERT_TRUE(answer_.ui->TopPendingInvite() && answer_.ui->TopPendingInvite()->has_value());

  hold_accepts_to_offer_ = true;
  answer_.ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
  answer_.ui->Apply(CallLifecycleEvent::AcceptClicked, call_id);
  DrainUntil([&]() {
    PumpWire();
    return offer_.stack->Engine() && offer_.stack->Engine()->IsActive() && offer_.ui->Phase() == CallPhase::InCall &&
           answer_.ui->Phase() == CallPhase::InCall;
  });
  ASSERT_FALSE(held_to_offer_.empty()) << "the accept never reached the offerer";
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::InCall) << "the answerer's hello stood in for the accept";
  EXPECT_TRUE(offer_.stack->Engine()->IsActive());
  // The answer mode (e.g. voice-only) rides the real accept: until it lands the offerer holds its auto camera.
  auto awaiting = offer_.stack->Reads()->AwaitingExplicitAnswerForCall(call_id);
  ASSERT_TRUE(awaiting);
  EXPECT_TRUE(*awaiting) << "an implicit accept is not the answer yet";
  auto video = offer_.stack->Reads()->VideoAllowedForCall(call_id);
  ASSERT_TRUE(video && video->has_value());
  EXPECT_FALSE(**video) << "V070 3: the safe value until the answer's body comes — no video to the callee";

  // The relay finally delivers the accept: idempotent.
  hold_accepts_to_offer_ = false;
  for (auto& msg : held_to_offer_) {
    offer_inbox_.push_back(std::move(msg));
  }
  held_to_offer_.clear();
  PumpWire();
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::InCall);
  EXPECT_TRUE(offer_.stack->Engine()->IsActive());
  awaiting = offer_.stack->Reads()->AwaitingExplicitAnswerForCall(call_id);
  ASSERT_TRUE(awaiting);
  EXPECT_FALSE(*awaiting) << "the late CallAccept is the answer";
  video = offer_.stack->Reads()->VideoAllowedForCall(call_id);
  ASSERT_TRUE(video && video->has_value());
  EXPECT_TRUE(**video) << "the answer allowed video";
  FinishAnswerLeaveExpectBothIdle(call_id);
}

// LS009 change 1: a 1:1 call that cannot connect ends. Both sides' connects fail: each ends the call (MediaUnavailable)
// with its failure as the end record, or takes the other's leave first (RemoteEnded). Either way nothing stays open,
// and the side that gave up has its end record for the app's failed page.
TEST_F(CallDualStackComposeTest, AOneToOneCallThatCannotConnectEndsOnBothSides) {
  Thread thread;
  thread.id = "thread-dual-fail-ends";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));
  offer_.transport->fail_connects = true;
  answer_.transport->fail_connects = true;
  auto started = StartCallNow(*offer_.ui, thread.id, false, {answer_.local_identity});
  ASSERT_TRUE(started) << started.error().message;
  const std::string call_id = started->call_id;
  PumpWire();
  answer_.ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
  answer_.ui->Apply(CallLifecycleEvent::AcceptClicked, call_id);
  const auto ended = [&](StackSide& side) {
    const LiveCall* call = Live(side, call_id);
    return call && call->State() == LiveCallState::Ended;
  };
  DrainUntil(
      [&]() {
        PumpWire();
        return ended(offer_) && ended(answer_);
      },
      30000);
  ASSERT_TRUE(ended(offer_)) << "offer";
  ASSERT_TRUE(ended(answer_)) << "answer";
  bool any_failed = false;
  for (StackSide* side : {&offer_, &answer_}) {
    const LiveCall* call = Live(*side, call_id);
    EXPECT_TRUE(call->EndReason() == LiveCallEndReason::MediaUnavailable ||
                call->EndReason() == LiveCallEndReason::RemoteEnded)
        << LiveCallEndReasonName(call->EndReason());
    if (call->EndReason() == LiveCallEndReason::MediaUnavailable) {
      any_failed = true;
      EXPECT_TRUE(call->Failure()) << "its end record";
      DrainUntil([&]() { return side->ui->FailedCallId() == call_id; }, 2000);
      EXPECT_EQ(side->ui->FailedCallId(), call_id) << "the UI reads it";
    }
  }
  EXPECT_TRUE(any_failed) << "someone gave up";
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::Idle);
  EXPECT_EQ(answer_.ui->Phase(), CallPhase::Idle);
}

TEST_F(CallDualStackComposeTest, OfferLeaveClearsAnswererIdle) {
  // CALLS remote end (symmetric): offerer Leave → answerer Idle without answer LeaveClicked.
  Thread thread;
  thread.id = "thread-dual-offer-leave";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));

  const std::string call_id = RunOfferAnswerToInCall(thread.id);
  ASSERT_FALSE(call_id.empty());
  FinishOfferLeaveExpectBothIdle(call_id);
  // The answerer is told why its call vanished — once; the side that left is not.
  const auto answer_end = answer_.ui->TakeRemoteEnd();
  ASSERT_TRUE(answer_end.has_value());
  EXPECT_EQ(answer_end->call_id, call_id);
  EXPECT_FALSE(answer_.ui->TakeRemoteEnd().has_value()) << "once per call";
  EXPECT_FALSE(offer_.ui->TakeRemoteEnd().has_value()) << "the leaver ended it itself";
}

// K014: hanging up says bye on the call's stream ahead of its close, so the peer never takes that
// close for a lost path; the leave on the control lane ends the peer's call as theirs.
TEST_F(CallDualStackComposeTest, HangingUpSaysByeOnTheCallsStream) {
  Thread thread;
  thread.id = "thread-dual-bye";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));
  const std::string call_id = RunOfferAnswerToInCall(thread.id);
  ASSERT_FALSE(call_id.empty());
  EXPECT_EQ(offer_.transport->hangup_calls, 0);

  FinishOfferLeaveExpectBothIdle(call_id);
  EXPECT_GE(offer_.transport->hangup_calls, 1) << "the side that left said bye";
  ExpectLive(answer_, call_id, LiveCallState::Ended, LiveCallEndReason::RemoteEnded, "answer");
}

// K014 as the app hangs up: it stops the call's media first, then sends the leave. The call is being left from the
// stop, so the stop says bye, and the leaver's call never reads Reconnecting before its leave closes it.
TEST_F(CallDualStackComposeTest, StoppingTheMediaBeforeTheLeaveStillSaysByeAndNeverShowsReconnecting) {
  Thread thread;
  thread.id = "thread-dual-stop-then-leave";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));
  const std::string call_id = RunOfferAnswerToInCall(thread.id);
  ASSERT_FALSE(call_id.empty());
  EXPECT_EQ(offer_.transport->hangup_calls, 0);

  offer_.ui->StopCallMedia(call_id);
  AppRuntime::RunUIAndOwnerTasks();
  EXPECT_GE(offer_.transport->hangup_calls, 1) << "the stop of a call being left says bye";
  const LiveCall* leaving = Live(offer_, call_id);
  ASSERT_NE(leaving, nullptr);
  EXPECT_TRUE(leaving->IsLeaving());
  EXPECT_NE(leaving->MediaStatus(), CallMediaStatus::Reconnecting) << CallMediaStatusName(leaving->MediaStatus());

  FinishOfferLeaveExpectBothIdle(call_id);
  ExpectLive(offer_, call_id, LiveCallState::Ended, LiveCallEndReason::LocalLeave, "offer");
  ExpectLive(answer_, call_id, LiveCallState::Ended, LiveCallEndReason::RemoteEnded, "answer");
  EXPECT_FALSE(offer_.ui->TakeRemoteEnd().has_value()) << "the leaver ended it itself";
}

// K014: the peer's bye with no call_leave behind it (lost on its way) still ends the call as the
// peer's end after a short grace — never as a failed connection, never Reconnecting.
TEST_F(CallDualStackComposeTest, APeersByeWithoutItsLeaveEndsTheCallAsTheirs) {
  Thread thread;
  thread.id = "thread-dual-bye-no-leave";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));
  const std::string call_id = RunOfferAnswerToInCall(thread.id);
  ASSERT_FALSE(call_id.empty());
  answer_.stack->Device()->Workflow().SetPeerByeLeaveGraceForTest(std::chrono::milliseconds(300));

  // The offerer's device ended the call: its bye reached the answerer's leg (gone with it); its
  // call_leave never arrives.
  ASSERT_TRUE(answer_.transport->last_callbacks.on_remote_ended);
  answer_.transport->active = false;
  answer_.transport->last_callbacks.on_remote_ended();
  bool looked_failed = false;
  DrainUntil(
      [&]() {
        AppRuntime::RunUIAndOwnerTasks();
        looked_failed |= answer_.ui->FailedCallId() == call_id ||
                         answer_.stack->Device()->Live().Status(call_id) == CallMediaStatus::Reconnecting;
        const LiveCall* call = Live(answer_, call_id);
        return call && call->State() == LiveCallState::Ended;
      },
      5000);
  ExpectLive(answer_, call_id, LiveCallState::Ended, LiveCallEndReason::RemoteEnded, "answer");
  EXPECT_FALSE(looked_failed) << "the peer hung up: no failure, no reconnecting";
  const auto end = answer_.ui->TakeRemoteEnd();
  ASSERT_TRUE(end.has_value()) << "told who ended it";
  EXPECT_EQ(end->call_id, call_id);
}

// K014: a call reconnecting after a lost path (the peer's `bye` lost with it) ends
// as the peer's end when its leave arrives — not as a failed connection.
TEST_F(CallDualStackComposeTest, ALeaveWhileReconnectingEndsTheCallAsTheirs) {
  Thread thread;
  thread.id = "thread-dual-leave-reconnecting";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));
  const std::string call_id = RunOfferAnswerToInCall(thread.id);
  ASSERT_FALSE(call_id.empty());

  ASSERT_TRUE(answer_.transport->last_callbacks.on_path_lost);
  answer_.transport->last_callbacks.on_path_lost();
  DrainUntil([&]() { return answer_.stack->Device()->Live().Status(call_id) == CallMediaStatus::Reconnecting; }, 3000);
  ASSERT_EQ(answer_.stack->Device()->Live().Status(call_id), CallMediaStatus::Reconnecting);

  offer_.ui->Apply(CallLifecycleEvent::LeaveClicked, call_id);
  bool looked_failed = false;
  DrainUntil([&]() {
    PumpWire();
    looked_failed |= answer_.ui->FailedCallId() == call_id;
    const LiveCall* call = Live(answer_, call_id);
    return call && call->State() == LiveCallState::Ended;
  });
  ExpectLive(answer_, call_id, LiveCallState::Ended, LiveCallEndReason::RemoteEnded, "answer");
  EXPECT_FALSE(looked_failed) << "the peer left: not a failed connection";
  EXPECT_TRUE(answer_.ui->TakeRemoteEnd().has_value());
  offer_inbox_.clear();
  answer_inbox_.clear();
}

TEST_F(CallDualStackComposeTest, OfferAnswerKCycleTeardown) {
  // B-TEARDOWN: Leave→Idle→second Invite→InCall on dual CallStack (no stuck listen/media).
  Thread thread;
  thread.id = "thread-dual-kcycle";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));

  const int connect_before = answer_.transport->connect_async_calls;
  const std::string call_1 = RunOfferAnswerInCallLeave(thread.id);
  ASSERT_FALSE(call_1.empty());
  EXPECT_FALSE(offer_.stack->WantEphemeralListen());
  EXPECT_FALSE(answer_.stack->WantEphemeralListen());
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::Idle);
  EXPECT_EQ(answer_.ui->Phase(), CallPhase::Idle);

  const std::string call_2 = RunOfferAnswerInCallLeave(thread.id);
  ASSERT_FALSE(call_2.empty());
  EXPECT_NE(call_1, call_2);
  EXPECT_GT(answer_.transport->connect_async_calls, connect_before);
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::Idle);
  EXPECT_EQ(answer_.ui->Phase(), CallPhase::Idle);
  EXPECT_FALSE(offer_.stack->HasActiveLocalCall());
  EXPECT_FALSE(answer_.stack->HasActiveLocalCall());
}

// --- V070's released-app lab: mixed roles, replayed in the two-stack rig ---------------------------------------------
// A "released" end here is this code with the released behaviour switched in: a released caller takes no frame or note
// on the leg as an accept (it waits for the relay's CallAccept), a released callee sends no note and may not dial.
// The wire fixtures are in call_session_logic_test (the invite) and live_pair_data_test (the note).

// V070 4: an invite received and not answered, or declined, opens no leg and sends nothing under the call's key.
TEST_F(CallDualStackComposeTest, AnInviteNotAnsweredOrDeclinedOpensNoLeg) {
  CarryNotesToOffer();
  const std::string call_id = PlaceAndRing("thread-dual-no-warmup");
  ASSERT_FALSE(call_id.empty());
  DrainUntil(
      [&]() {
        PumpWire();
        return false;
      },
      300);
  EXPECT_EQ(answer_.transport->connect_async_calls, 0) << "ringing: no dial";
  EXPECT_EQ(answer_.transport->notes_sent, 0);
  EXPECT_FALSE(offer_inbound_cbs_.on_media) << "no leg reached the caller";

  answer_.ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
  answer_.ui->Apply(CallLifecycleEvent::DeclineClicked, call_id);
  DrainUntil([&]() {
    PumpWire();
    return answer_.ui->Phase() == CallPhase::Idle && offer_.ui->Phase() == CallPhase::Idle;
  });
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::Idle);
  EXPECT_EQ(answer_.transport->connect_async_calls, 0) << "declined: no dial";
  EXPECT_EQ(answer_.transport->notes_sent, 0);
  EXPECT_FALSE(offer_inbound_cbs_.on_media);
}

// V070 lab — a released caller with this callee: the callee dials at its accept and sends its accept on the leg; the
// caller takes neither as the answer and rings on until the relay's CallAccept, then its own dial joins the callee's
// leg (glare settles it). The call sets up as today.
TEST_F(CallDualStackComposeTest, AReleasedCallerTakesThisCalleeByItsCallAccept) {
  released_offerer_ = true;
  int notes_dropped = 0;
  answer_.transport->send_note = [&notes_dropped](const std::string&, const std::vector<uint8_t>&) -> Roe<void> {
    ++notes_dropped; // the released end reads `note` as Unknown and ignores it
    return {};
  };
  const std::string call_id = PlaceAndRing("thread-dual-released-caller");
  ASSERT_FALSE(call_id.empty());
  AcceptHoldingTheRelaysAccept(call_id);
  ASSERT_EQ(answer_.ui->Phase(), CallPhase::InCall);
  EXPECT_GE(answer_.transport->connect_async_calls, 1) << "the callee dialed at its accept";
  EXPECT_GE(notes_dropped, 1) << "and sent its accept on the leg";
  DrainUntil(
      [&]() {
        PumpWire();
        return false;
      },
      300);
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::OutboundCalling) << "a released caller rings on until the relay's accept";

  ReleaseHeldAccepts();
  DrainUntil([&]() {
    PumpWire();
    return offer_.ui->Phase() == CallPhase::InCall && offer_.stack->Engine() && offer_.stack->Engine()->IsActive();
  });
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::InCall);
  EXPECT_EQ(answer_.ui->Phase(), CallPhase::InCall);
  EXPECT_TRUE(offer_.stack->Engine()->IsActive());
  FinishAnswerLeaveExpectBothIdle(call_id);
}

// V070 lab — a released callee that does not dial, with this caller: no leg comes before its CallAccept; the caller
// rings on (it parked meanwhile), then dials on `accept_in` as today.
TEST_F(CallDualStackComposeTest, AReleasedCalleeThatDoesNotDialIsReachedOnItsAccept) {
  answer_.transport->peer_inbound = nullptr; // no reverse dial reaches the caller; no notes on its transport
  const std::string call_id = PlaceAndRing("thread-dual-released-callee");
  ASSERT_FALSE(call_id.empty());
  AcceptHoldingTheRelaysAccept(call_id);
  DrainUntil(
      [&]() {
        PumpWire();
        return false;
      },
      300);
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::OutboundCalling) << "nothing arrived: the caller waits for the accept";
  const int dials_before = offer_.transport->connect_async_calls;

  ReleaseHeldAccepts();
  DrainUntil([&]() {
    PumpWire();
    return offer_.ui->Phase() == CallPhase::InCall && offer_.stack->Engine() && offer_.stack->Engine()->IsActive();
  });
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::InCall);
  EXPECT_GT(offer_.transport->connect_async_calls, dials_before) << "the caller dialed on accept_in";
  EXPECT_TRUE(offer_.stack->Engine()->IsActive());
  FinishAnswerLeaveExpectBothIdle(call_id);
}

TEST_F(CallDualStackComposeTest, OfferInviteAnswerDeclineClearsOfferer) {
  // CALLS: answer Decline → CallDecline on wire → offerer Idle (no LeaveClicked / TTL).
  Thread thread;
  thread.id = "thread-dual-decline";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));

  auto started = StartCallNow(*offer_.ui, thread.id, false, {answer_.local_identity});
  ASSERT_TRUE(started) << started.error().message;
  const std::string call_id = started->call_id;
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::OutboundCalling);

  PumpWire();
  auto pending = answer_.ui->TopPendingInvite();
  ASSERT_TRUE(pending && pending->has_value());
  EXPECT_EQ((*pending)->call_id, call_id);

  answer_.ui->Apply(CallLifecycleEvent::InviteSeen, call_id);
  answer_.ui->Apply(CallLifecycleEvent::DeclineClicked, call_id);

  DrainUntil([&]() {
    PumpWire();
    return answer_.ui->Phase() == CallPhase::Idle && offer_.ui->Phase() == CallPhase::Idle &&
           !offer_.stack->HasActiveLocalCall();
  });
  EXPECT_EQ(answer_.ui->Phase(), CallPhase::Idle);
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::Idle) << "offerer must Idle on remote Decline without local LeaveClicked";
  EXPECT_FALSE(offer_.stack->HasActiveLocalCall());
  EXPECT_FALSE(answer_.stack->HasActiveLocalCall());
  ExpectLive(answer_, call_id, LiveCallState::Ended, LiveCallEndReason::Declined, "answer");
  ExpectLive(offer_, call_id, LiveCallState::Ended, LiveCallEndReason::DeclinedByPeer, "offer");
  // The caller is told the call was declined; the one who declined is told nothing.
  const auto offer_end = offer_.ui->TakeRemoteEnd();
  ASSERT_TRUE(offer_end.has_value());
  EXPECT_TRUE(offer_end->declined);
  EXPECT_FALSE(answer_.ui->TakeRemoteEnd().has_value());
}

TEST_F(CallDualStackComposeTest, AcceptSecondInviteEndsPriorActiveCall) {
  // B-CONFLICT: Accept call B while InCall on A ends A (LeaveCallIfActiveExcept) across stacks.
  Thread thread;
  thread.id = "thread-dual-conflict";
  thread.kind = ThreadKind::Direct;
  thread.title = "Answer";
  thread.updated_at = util::NowUnixMs();
  ASSERT_TRUE(offer_.store->UpsertThread(thread));

  const std::string call_a = RunOfferAnswerToInCall(thread.id);
  ASSERT_FALSE(call_a.empty());
  auto active_a = answer_.ui->ActiveLocalCall();
  ASSERT_TRUE(active_a && active_a->has_value());
  EXPECT_EQ((*active_a)->call_id, call_a);

  // Second outbound invite while still InCall on A.
  auto started_b = StartCallNow(*offer_.ui, thread.id, false, {answer_.local_identity});
  ASSERT_TRUE(started_b) << started_b.error().message;
  const std::string call_b = started_b->call_id;
  EXPECT_NE(call_a, call_b);
  // Offerer LeaveCallIfActiveExcept ends A when starting B.
  {
    auto offer_active = offer_.ui->ActiveLocalCall();
    ASSERT_TRUE(offer_active && offer_active->has_value());
    EXPECT_EQ((*offer_active)->call_id, call_b);
  }

  auto key_b = offer_.stack->MediaKeys()->LoadEpochKey(call_b, 1);
  ASSERT_TRUE(key_b && key_b->has_value());
  ASSERT_TRUE(answer_.stack->MediaKeys()->PutEpochKey(call_b, 1, **key_b));

  PumpWire();
  // Answer may still show A active until Accept B; pending B should be visible.
  auto pending_b = answer_.ui->TopPendingInvite();
  ASSERT_TRUE(pending_b && pending_b->has_value());
  EXPECT_EQ((*pending_b)->call_id, call_b);

  answer_.ui->Apply(CallLifecycleEvent::InviteSeen, call_b);
  answer_.ui->Apply(CallLifecycleEvent::AcceptClicked, call_b);

  DrainUntil([&]() {
    PumpWire();
    auto active = answer_.ui->ActiveLocalCall();
    return active && active->has_value() && (*active)->call_id == call_b && answer_.ui->Phase() == CallPhase::InCall &&
           offer_.ui->Phase() == CallPhase::InCall;
  });
  auto active_b = answer_.ui->ActiveLocalCall();
  ASSERT_TRUE(active_b && active_b->has_value());
  EXPECT_EQ((*active_b)->call_id, call_b);

  // Prior call A must be ended on both sides.
  auto offer_a = offer_.stack->Reads()->ActiveLocalCall();
  ASSERT_TRUE(offer_a);
  if (offer_a->has_value()) {
    EXPECT_NE((*offer_a)->call_id, call_a);
  }
  auto answer_sessions = answer_.stack->Calls();
  ASSERT_TRUE(answer_sessions);
  // ActiveLocalCall is only the joined call — A must not be the active one.
  EXPECT_EQ((*active_b)->call_id, call_b);
  // One active call: placing B ended A on the offerer (Superseded); its Leave reached the answerer
  // before B's invite, so there A was ended by the peer.
  ExpectLive(offer_, call_a, LiveCallState::Ended, LiveCallEndReason::Superseded, "offer A");
  ExpectLive(answer_, call_a, LiveCallState::Ended, LiveCallEndReason::RemoteEnded, "answer A");
  ExpectLive(answer_, call_b, LiveCallState::Joined, LiveCallEndReason::None, "answer B");
  ExpectLive(offer_, call_b, LiveCallState::Joined, LiveCallEndReason::None, "offer B");

  FinishAnswerLeaveExpectBothIdle(call_b);
}

// --- "Call again" on a 1:1 call that could not connect -------------------------------------------------------------
// LS009 change 1: a 1:1 call whose media failed has ended on both sides (each side's own failure, or the other's
// leave); "Call again" is a new call. What stays to pin is the old call's leaves arriving around the new call.

TEST_F(CallDualStackComposeTest, CallAgainAfterAFailedCallRingsTheOtherSide) {
  const Thread thread = DmOn(offer_, "thread-redial-one");
  const std::string failed = BothFailed(thread.id);
  ASSERT_FALSE(failed.empty());
  const std::string again = CallAgain(offer_, answer_, thread.id, failed);
  PumpWire();
  auto pending = answer_.ui->TopPendingInvite();
  ASSERT_TRUE(pending && pending->has_value()) << "the new call rings";
  EXPECT_EQ((*pending)->call_id, again);
  Answer(answer_, again);
  DrainUntil([&]() {
    PumpWire();
    return BothIn(again);
  });
  EXPECT_TRUE(BothIn(again)) << "connected";
}

// The new invite overtakes the failed call's leave; the leave lands right after the ring (before the answer).
TEST_F(CallDualStackComposeTest, CallAgainWhoseInviteOvertakesTheLeaveEndsInOneCall) {
  const Thread thread = DmOn(offer_, "thread-redial-overtake");
  const std::string failed = BothFailed(thread.id, /*hold_leaves=*/true);
  const std::string again = CallAgain(offer_, answer_, thread.id, failed);
  PumpWire();
  ASSERT_FALSE(held_to_answer_any_.empty()) << "the leave was held";
  auto pending = answer_.ui->TopPendingInvite();
  ASSERT_TRUE(pending && pending->has_value());
  EXPECT_EQ((*pending)->call_id, again) << "rings";
  ReleaseHeld();
  PumpWire();
  Answer(answer_, again);
  DrainUntil([&]() {
    PumpWire();
    return BothIn(again);
  });
  EXPECT_TRUE(BothIn(again)) << "exactly the new call, both in it";
  ExpectLive(answer_, failed, LiveCallState::Ended, LiveCallEndReason::MediaUnavailable, "only the old call ended");
  ExpectLive(answer_, again, LiveCallState::Joined, LiveCallEndReason::None, "answer's new call");
}

// The failed call's leave arrives only after the new call is up.
TEST_F(CallDualStackComposeTest, CallAgainWhoseLeaveLandsAfterTheNewCallConnectedLeavesItUp) {
  const Thread thread = DmOn(offer_, "thread-redial-late-leave");
  const std::string failed = BothFailed(thread.id, /*hold_leaves=*/true);
  const std::string again = CallAgain(offer_, answer_, thread.id, failed);
  PumpWire();
  Answer(answer_, again);
  DrainUntil([&]() {
    PumpWire();
    return BothIn(again);
  });
  ASSERT_TRUE(BothIn(again));
  ASSERT_FALSE(held_to_answer_any_.empty());
  ReleaseHeld();
  PumpWire();
  EXPECT_TRUE(BothIn(again)) << "the old call's leave ends nothing of the new one";
  ExpectLive(answer_, again, LiveCallState::Joined, LiveCallEndReason::None, "answer's new call");
  ExpectLive(offer_, again, LiveCallState::Joined, LiveCallEndReason::None, "offer's new call");
}

TEST_F(CallDualStackComposeTest, BothPressingCallAgainAtOnceEndInOneCall) {
  const Thread offer_thread = DmOn(offer_, "thread-redial-both-a");
  const Thread answer_thread = DmOn(answer_, "dm:" + offer_.local_identity);
  const std::string failed = BothFailed(offer_thread.id);
  const std::string from_offer = CallAgain(offer_, answer_, offer_thread.id, failed);
  const std::string from_answer = CallAgain(answer_, offer_, answer_thread.id, failed);
  const std::string winner = std::min(from_offer, from_answer);
  DrainUntil([&]() {
    PumpWire();
    return BothIn(winner);
  });
  EXPECT_TRUE(BothIn(winner)) << "one call, both in it";
  for (StackSide* side : {&offer_, &answer_}) {
    auto pending = side->ui->TopPendingInvite();
    EXPECT_TRUE(pending && !pending->has_value()) << "nothing left ringing";
  }
}

// Both invites cross ahead of both leaves; the leaves land right after the invites.
TEST_F(CallDualStackComposeTest, BothCallAgainWithTheInvitesAheadOfTheLeavesEndInOneCall) {
  const Thread offer_thread = DmOn(offer_, "thread-redial-both-overtake-a");
  const Thread answer_thread = DmOn(answer_, "dm:" + offer_.local_identity);
  const std::string failed = BothFailed(offer_thread.id, /*hold_leaves=*/true);
  const std::string from_offer = CallAgain(offer_, answer_, offer_thread.id, failed);
  const std::string from_answer = CallAgain(answer_, offer_, answer_thread.id, failed);
  const std::string winner = std::min(from_offer, from_answer);
  PumpWire(1); // the invites cross
  ASSERT_FALSE(held_to_offer_any_.empty());
  ASSERT_FALSE(held_to_answer_any_.empty());
  ReleaseHeld();
  DrainUntil([&]() {
    PumpWire();
    return BothIn(winner);
  });
  EXPECT_TRUE(BothIn(winner)) << "one call, both in it";
}

// Both leaves land only after the merged call is up.
TEST_F(CallDualStackComposeTest, BothCallAgainWithTheLeavesAfterTheCallConnectedLeaveItUp) {
  const Thread offer_thread = DmOn(offer_, "thread-redial-both-late-a");
  const Thread answer_thread = DmOn(answer_, "dm:" + offer_.local_identity);
  const std::string failed = BothFailed(offer_thread.id, /*hold_leaves=*/true);
  const std::string from_offer = CallAgain(offer_, answer_, offer_thread.id, failed);
  const std::string from_answer = CallAgain(answer_, offer_, answer_thread.id, failed);
  const std::string winner = std::min(from_offer, from_answer);
  DrainUntil([&]() {
    PumpWire();
    return BothIn(winner);
  });
  ASSERT_TRUE(BothIn(winner));
  ReleaseHeld();
  PumpWire();
  EXPECT_TRUE(BothIn(winner)) << "the old call's leaves end nothing of the new one";
  ExpectLive(offer_, winner, LiveCallState::Joined, LiveCallEndReason::None, "offer");
  ExpectLive(answer_, winner, LiveCallState::Joined, LiveCallEndReason::None, "answer");
}

// One side calls again; the other pressed "Try later" before the new invite reached it. Its late leave of the old call
// reaches the new caller's calling page and changes nothing there.
TEST_F(CallDualStackComposeTest, CallAgainReachesASideThatAlreadyPressedTryLater) {
  const Thread thread = DmOn(offer_, "thread-redial-try-later");
  const std::string failed = BothFailed(thread.id, /*hold_leaves=*/true); // the answerer's "Try later": its leave
  hold_invites_to_answer_ = true;
  const std::string again = CallAgain(offer_, answer_, thread.id, failed);
  PumpWire();
  ASSERT_EQ(offer_.ui->Phase(), CallPhase::OutboundCalling);
  ReleaseHeld(); // the answerer's leave of the old call reaches the calling side
  PumpWire();
  EXPECT_EQ(offer_.ui->Phase(), CallPhase::OutboundCalling) << "still calling";
  EXPECT_EQ(offer_.ui->ActiveCallId(), again);
  EXPECT_FALSE(offer_.ui->TakeRemoteEnd().has_value()) << "nothing to tell about the old call";
  hold_invites_to_answer_ = false;
  for (auto& msg : held_invites_to_answer_) {
    answer_inbox_.push_back(std::move(msg));
  }
  held_invites_to_answer_.clear();
  PumpWire();
  auto pending = answer_.ui->TopPendingInvite();
  ASSERT_TRUE(pending && pending->has_value()) << "it rings as a plain call";
  EXPECT_EQ((*pending)->call_id, again);
  Answer(answer_, again);
  DrainUntil([&]() {
    PumpWire();
    return BothIn(again);
  });
  EXPECT_TRUE(BothIn(again));
}

// The network binding is lent (calls-through-live CT003): the calls hear this device's network through it on their own
// owner, and let it go with their sessions, so its owner may close it and lend another for the next profile.
TEST_F(CallDualStackComposeTest, ALentNetworkBringsItsNewsAndIsLetGoWithTheSessions) {
  NetworkState cellular;
  cellular.online = true;
  cellular.transport = NetworkTransport::Cellular;
  ASSERT_NE(offer_.stack->LocalMobility(), MobilityClass::Mobile);
  offer_.network->OnLocalNetworkChanged(cellular, nullptr);
  EXPECT_NE(offer_.stack->LocalMobility(), MobilityClass::Mobile) << "posted to the calls owner, never run inline";
  AppRuntime::RunUIAndOwnerTasks();
  EXPECT_EQ(offer_.stack->LocalMobility(), MobilityClass::Mobile);

  offer_.stack->ResetSessions();
  offer_.network.reset(); // closed by its owner; the stack asks it nothing more
  offer_.stack->OnMeshServicesStarted();
  offer_.stack->AbortCallMediaForShutdown();
  offer_.stack->FinishMeshStop();

  // The next profile's binding hears the device's network before the sessions are built on it.
  BindSideNetwork(offer_);
  NetworkState wifi;
  wifi.online = true;
  wifi.transport = NetworkTransport::Wifi;
  offer_.network->OnLocalNetworkChanged(wifi, nullptr);
  offer_.deps.network = offer_.network.get();
  offer_.stack->BuildSessions(offer_.deps);
  AppRuntime::RunUIAndOwnerTasks();
  EXPECT_TRUE(offer_.ui->Available());
  EXPECT_NE(offer_.stack->LocalMobility(), MobilityClass::Mobile) << "told when the stack came to it";
  offer_.network->OnLocalNetworkChanged(cellular, nullptr);
  AppRuntime::RunUIAndOwnerTasks();
  EXPECT_EQ(offer_.stack->LocalMobility(), MobilityClass::Mobile) << "heard through the new binding";
}

} // namespace
} // namespace pp::calls
