#include "live/hub/LiveSession.h"

#include "live/types/MediaRelayStream.h"
#include "live/types/MediaSessionsOwner.h"
#include "common/runtime/AppRuntime.h"

#include <algorithm>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {

LiveSession::LiveSession(std::string session_id, IMediaSessionEngine& engine, const ILivePolicy& policy)
    : session_id_(std::move(session_id)),
      engine_(engine),
      policy_(policy),
      engine_handle_(std::make_shared<LiveEngineHandle>(session_id_, engine)),
      liveness_(policy.Liveness(session_id_)) {}

Roe<void> LiveSession::StartEngine(MediaPacketSendFn send) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  return engine_.StartDuplex(session_id_, std::move(send));
}

Roe<void> LiveSession::StartEngineFor(const LivePathKind path, MediaPacketSendFn send) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (claim_ && !claim_->AllowsPathOp(claim_->Acquire(session_id_))) {
    return Error("media seat will not hold call " + session_id_);
  }
  if (auto started = StartEngine(std::move(send)); !started) {
    return started;
  }
  if (claim_) {
    claim_->NoteStart(session_id_);
    // NoteStart bumps the epoch; the session must still hold the claim (a concurrent release lost it).
    if (!claim_->IsBound(session_id_)) {
      StopEngine();
      return Error("media seat lost call " + session_id_ + " during start");
    }
  }
  NoteEngineStarted(path);
  return {};
}

bool LiveSession::MayHandOffPair(LiveMediaClaim::Token* token) const {
  if (!claim_) {
    return true;
  }
  const LiveMediaClaim::Token held = claim_->CurrentToken();
  // Another session took the claim (or none holds it): this session's pair link is not ours to drop now.
  if (held.session_id != session_id_ || !claim_->AllowsPathOp(held)) {
    return false;
  }
  if (token) {
    *token = held;
  }
  return true;
}

LiveRelayPath& LiveSession::OpenRelayPath(LiveRelayPathSpec spec) {
  CloseRelayPath();
  frame_channel_ = std::make_shared<LiveFrameChannel>(session_id_, std::move(spec.frame_context), engine_handle_,
                                                      std::move(spec.send), *spec.clock);
  frame_channel_->SetDataPlane(data_);
  relay_seat_ = std::make_unique<LiveRelaySeat>(std::move(spec.seat_ports));
  relay_path_ = std::make_unique<LiveRelayPath>(session_id_, *frame_channel_, *relay_seat_, *engine_handle_, keys_,
                                                static_cast<ILiveParticipantsOwner&>(*this), liveness_, *spec.signals,
                                                policy_, *spec.clock);
  relay_path_->SetEvents(events_);
  return *relay_path_;
}

void LiveSession::SetOutbox(OwnerOutbox<LiveEvent> outbox) {
  events_.Cancel(data_wake_);
  events_ = std::move(outbox);
  BindDataEvents();
  if (relay_path_) {
    relay_path_->SetEvents(events_); // what the relay path finds goes up through the session's outbox
  }
}

void LiveSession::CloseRelayPath() {
  relay_path_.reset();
  relay_seat_.reset();
  frame_channel_.reset();
}

LivePairPath& LiveSession::OpenPairPath(const LivePairPathSpec spec) {
  pair_path_ = std::make_unique<LivePairPath>(session_id_, policy_, *spec.transport, *spec.reach);
  return *pair_path_;
}

void LiveSession::TakeSeat(LiveSeatAttach at, std::function<void(Roe<void>)> done) {
  if (!relay_path_) {
    done(Error("no relay path open for session " + session_id_));
    return;
  }
  relay_path_->TakeSeat(std::move(at), std::move(done));
}

void LiveSession::MoveSeat(LiveSeatAttach at, std::function<void(Roe<void>)> done) {
  if (!relay_path_) {
    done(Error("no relay path open for session " + session_id_));
    return;
  }
  relay_path_->MoveSeat(std::move(at), std::move(done));
}

void LiveSession::LeaveSeat() {
  if (relay_path_) {
    relay_path_->LeaveSeat();
  }
}

void LiveSession::StopRelayPath() {
  if (relay_path_) {
    relay_path_->Stop();
  }
}

void LiveSession::ConnectPair(LivePairConnectRequest request, LivePairConnectHooks hooks) {
  ++path_epoch_; // a connect supersedes the pair's earlier work
  if (pair_path_) {
    pair_path_->Start(std::move(request), std::move(hooks), path_epoch_);
  }
}

void LiveSession::AbortPair() {
  ++path_epoch_;
  if (pair_path_) {
    pair_path_->Abort();
  }
}

void LiveSession::StepPairLiveness(const LiveLivenessInput& in) {
  const ParticipantLivenessSample sample = SampleParticipants(participants_, in);
  const ParticipantLivenessStep step = liveness_.Step(sample);
  participants_.ApplyLivenessStep(step);
  (void)ReportLivenessStep(step, sample, liveness_.Windows(), session_id_, events_, /*pair=*/true);
}

void LiveSession::ResetLiveness() {
  liveness_.Reset();
  participants_.ResetClocks();
}

void LiveSession::SetSelf(const LiveParticipantId& self) {
  if (self == self_) {
    return;
  }
  self_ = self;
  local_stream_id_ = self_.empty() ? 0 : PublisherStreamIdForIdentity(self_);
}

uint32_t LiveSession::StreamIdOf(const LiveParticipantId& who) const {
  if (who == self_ && local_stream_id_ != 0) {
    return local_stream_id_;
  }
  if (const LiveParticipant* participant = participants_.Find(who)) {
    return participant->StreamId();
  }
  return PublisherStreamIdForIdentity(who);
}

LiveSessionView LiveSession::View() const {
  LiveSessionView view;
  view.id = session_id_;
  view.local_stream_id = local_stream_id_;
  for (const LiveParticipant* participant : participants_.InSession()) {
    view.participants.push_back({participant->Id(), participant->Role(), participant->StreamId(),
                                 participant->SenderState(), participant->Clock().Quiet()});
  }
  return view;
}

void LiveSession::NoteEngineStarted(const LivePathKind leg) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  engine_handle_->NoteStarted(leg);
}

void LiveSession::StopEngine() {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  engine_.Stop();
}

Roe<void> LiveSession::SetCamera(const bool enabled, const int display_rotation_degrees) {
  return engine_.SetCameraEnabled(enabled, display_rotation_degrees);
}

LivePathStep LiveSession::StepPath(const LivePathEvent event, const LivePathFacts& facts) {
  const LivePathStep step = DecidePathStep(path_, event, facts);
  if (step.decision == LivePathDecision::Transition) {
    path_ = step.next;
  }
  return step;
}

void LiveSession::EnableDataChannel(const uint8_t channel) {
  data_->Enable(channel);
}

bool LiveSession::DataOnRelay() const {
  return frame_channel_ && frame_channel_->HasLiveKeys() && path_.On(LivePathKind::RelaySeat) && path_.Runs();
}

Roe<void> LiveSession::SendData(const uint8_t channel, const uint16_t lifetime_ms,
                                const std::span<const uint8_t> message) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  Roe<void> sent = Error("live data: no path carries the session " + session_id_);
  if (DataOnRelay()) {
    sent = frame_channel_->SendData(channel, lifetime_ms, message);
  } else if (pair_path_) {
    sent = pair_path_->Transport().SendData(channel, lifetime_ms, std::vector<uint8_t>(message.begin(), message.end()));
  }
  if (sent) {
    ArmDataWake(); // its last frame goes once more if nothing follows
  }
  return sent;
}

std::optional<int64_t> LiveSession::DataDueInMs() const {
  std::optional<int64_t> due = data_->NextDueInMs();
  const auto sooner = [&due](const std::optional<int64_t> in) {
    if (in && (!due || *in < *due)) {
      due = in;
    }
  };
  if (frame_channel_) {
    sooner(frame_channel_->DataDueInMs());
  }
  if (pair_path_) {
    sooner(pair_path_->Transport().DataDueInMs());
  }
  return due;
}

void LiveSession::StepData() {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  LiveDataPlane::Asks asks = data_->Tick();
  if (frame_channel_) {
    frame_channel_->StepData(asks.relay);
  }
  if (pair_path_) {
    ILiveTransport& pair = pair_path_->Transport();
    for (const auto& ask : asks.pair) {
      (void)pair.AskData(ask.channel, ask.seqs);
    }
    pair.StepData();
  }
}

void LiveSession::SetDataClock(const pp::adp::Clock* clock) {
  data_clock_ = clock;
  data_->SetClock(clock);
  BindDataEvents();
}

void LiveSession::BindDataEvents() {
  if (!data_clock_) {
    data_->SetHandlers({}, {});
    data_->SetOnDue({});
    return;
  }
  // Any thread (the paths' I/O for a message): the outbox takes them to the owner.
  data_->SetHandlers(
      [events = events_](const LiveDataMessage& message) { events.Emit(LiveEvent{live_event::DataMessage{message}}); },
      [events = events_](const LiveDataLoss& loss) { events.Emit(LiveEvent{live_event::DataLost{loss}}); });
  data_->SetOnDue([events = events_]() { events.Emit(LiveEvent{live_event::DataWake{}}); });
}

void LiveSession::OnDataWake() {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  data_wake_ = 0; // fired (or an early wake: the one armed is replaced below)
  if (!data_clock_) {
    return;
  }
  StepData();
  ArmDataWake();
}

void LiveSession::ArmDataWake() {
  if (!data_clock_) {
    return;
  }
  events_.Cancel(data_wake_);
  if (const auto wait = DataDueInMs()) {
    data_wake_ = events_.After(std::chrono::milliseconds(*wait), LiveEvent{live_event::DataWake{}});
  }
}

} // namespace pp::live
