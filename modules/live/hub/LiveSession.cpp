#include "live/hub/LiveSession.h"

#include "live/types/MediaRelayStream.h"
#include "live/types/MediaSessionsOwner.h"
#include "common/runtime/AppRuntime.h"
#include "common/LogText.h"

#include <algorithm>
#include <utility>
#include "live/types/Names.h"

namespace pp::live {

namespace {
logging::Logger& VideoLog() {
  static logging::Logger logger = logging::getLogger("LiveSession");
  return logger;
}
} // namespace

LiveSession::LiveSession(std::string session_id, IMediaSessionEngine& engine, const ILivePolicy& policy)
    : session_id_(std::move(session_id)),
      engine_(engine),
      policy_(policy),
      engine_handle_(std::make_shared<LiveEngineHandle>(session_id_, engine)),
      liveness_(policy.Liveness(session_id_)) {}

Roe<void> LiveSession::StartEngine(MediaPacketSendFn send) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (send) {
    // A media frame sent is heard like any other (the engine's thread): no keepalive is due while frames go.
    send = [send = std::move(send), sent = media_sent_](const MediaPacket& pkt) {
      send(pkt);
      sent->store(true, std::memory_order_relaxed);
    };
  }
  auto started = engine_.StartDuplex(session_id_, std::move(send));
  if (started && video_taken_streams_) {
    ApplyVideoChoice(); // an engine session starts with no wish (first come): tell it this session's
  }
  return started;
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
  relay_path_->SetWantedVideo(video_taken_streams_);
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

void LiveSession::ConnectPair(LivePairConnectParams params, LivePairCallbacks callbacks, const LivePairIntent& intent,
                              LivePairConnectHooks hooks) {
  ++path_epoch_; // a connect supersedes the pair's earlier work
  if (pair_path_) {
    pair_path_->Start(std::move(params), std::move(callbacks), intent, std::move(hooks), path_epoch_);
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
  ChooseVideo();
}

const LiveParticipant& LiveSession::Admit(const LiveParticipantId& who, const LiveRole role) {
  const LiveParticipant& admitted = participants_.Admit(who, role);
  ChooseVideo();
  return admitted;
}

void LiveSession::SetSenderState(const LiveParticipantId& who, const LiveSenderState& sender) {
  participants_.SetSenderState(who, sender);
  ChooseVideo();
}

void LiveSession::SetVideoWish(std::optional<LiveVideoWish> wish) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (wish == video_wish_) {
    return;
  }
  video_wish_ = std::move(wish);
  ChooseVideo();
}

std::optional<std::vector<LiveParticipantId>> LiveSession::VideoTaken() const {
  return video_taken_;
}

void LiveSession::ChooseVideo() {
  std::optional<std::vector<LiveParticipantId>> taken;
  std::optional<std::vector<uint32_t>> streams;
  if (video_wish_) {
    taken.emplace();
    streams.emplace();
    const std::size_t limit = std::min(video_wish_->count, engine_.RemoteVideoCeiling());
    for (const LiveParticipantId& who : video_wish_->order) {
      if (taken->size() >= limit) {
        break;
      }
      const LiveParticipant* participant = participants_.Find(who);
      if (who == self_ || !participant || !participant->InSession() ||
          std::find(taken->begin(), taken->end(), who) != taken->end()) {
        continue;
      }
      // Sending video, as their roster row says (V060): a camera off or paused sends none to take.
      if (const LiveSenderState& sender = participant->SenderState(); !sender.camera || sender.camera_paused) {
        continue;
      }
      taken->push_back(who);
      streams->push_back(participant->StreamId());
    }
  }
  if (streams == video_taken_streams_) {
    video_taken_ = std::move(taken);
    return;
  }
  video_taken_ = std::move(taken);
  video_taken_streams_ = std::move(streams);
  std::string text = "first_come";
  if (video_taken_) {
    text.clear();
    for (const LiveParticipantId& who : *video_taken_) {
      text += (text.empty() ? "" : ",") + who;
    }
    text = "[" + text + "]";
  }
  VideoLog().info << "video taken=" << text << " session=" << pp::logging::LogId(session_id_);
  ApplyVideoChoice();
}

void LiveSession::ApplyVideoChoice() {
  engine_handle_->SetWantedRemoteVideo(video_taken_streams_);
  if (relay_path_) {
    relay_path_->SetWantedVideo(video_taken_streams_);
  }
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
    const bool taken = !video_taken_ ||
                       std::find(video_taken_->begin(), video_taken_->end(), participant->Id()) != video_taken_->end();
    view.participants.push_back({participant->Id(), participant->Role(), participant->StreamId(),
                                 participant->SenderState(), participant->Clock().Quiet(),
                                 participant->Clock().Hearing(), taken});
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
    if (KeepaliveMs() > 0 && data_clock_) {
      if (data_sent_ms_ < 0) {
        data_sent_ms_ = data_clock_->NowMs(); // its silence counts from its first path
      }
      ArmDataWake();
    }
  }
  return step;
}

void LiveSession::EnableDataChannel(const uint8_t channel) {
  if (channel == kLiveSignalChannel) {
    return; // live's signals' (live-products LP002): never the product's data
  }
  data_->Enable(channel);
}

bool LiveSession::DataOnRelay() const {
  return frame_channel_ && frame_channel_->HasLiveKeys() && path_.On(LivePathKind::RelaySeat) && path_.Runs();
}

Roe<void> LiveSession::SendData(const uint8_t channel, const uint16_t lifetime_ms,
                                const std::span<const uint8_t> message) {
  if (channel == kLiveSignalChannel) {
    return Error("live data: channel 15 is live's signals' (a product's channels are 0-14)");
  }
  return SendOnChannel(channel, lifetime_ms, message);
}

Roe<void> LiveSession::SendSignalMessage(const uint16_t lifetime_ms, const std::span<const uint8_t> message) {
  return SendOnChannel(kLiveSignalChannel, lifetime_ms, message);
}

Roe<void> LiveSession::SendOnChannel(const uint8_t channel, const uint16_t lifetime_ms,
                                     const std::span<const uint8_t> message) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  Roe<void> sent = Error("live data: no path carries the session " + session_id_);
  if (DataOnRelay()) {
    sent = frame_channel_->SendData(channel, lifetime_ms, message);
  } else if (pair_path_) {
    sent = pair_path_->Transport().SendData(channel, lifetime_ms, std::vector<uint8_t>(message.begin(), message.end()));
  }
  if (sent) {
    if (data_clock_) {
      data_sent_ms_ = data_clock_->NowMs();
    }
    ArmDataWake(); // its last frame goes once more if nothing follows
  }
  return sent;
}

int64_t LiveSession::KeepaliveMs() const {
  return LiveKeepaliveMs(policy_.Liveness(session_id_));
}

std::optional<int64_t> LiveSession::KeepaliveDueInMs() const {
  const int64_t keepalive = KeepaliveMs();
  if (keepalive <= 0 || !data_clock_ || !path_.Runs()) {
    return std::nullopt;
  }
  if (data_sent_ms_ < 0) {
    return keepalive;
  }
  return std::max<int64_t>(0, data_sent_ms_ + keepalive - data_clock_->NowMs());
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
  sooner(KeepaliveDueInMs());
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
  if (data_clock_ && media_sent_->exchange(false, std::memory_order_relaxed)) {
    data_sent_ms_ = data_clock_->NowMs(); // media went since (when exactly does not matter: it only delays the next)
  }
  if (const auto keepalive = KeepaliveDueInMs(); keepalive && *keepalive == 0) {
    // Sent nothing for a while: an empty message on live's channel, which the others' clocks count and their signals
    // ignore.
    const auto lifetime = static_cast<uint16_t>(std::clamp<int64_t>(KeepaliveMs(), kLiveDataMinLifetimeMs, 60'000));
    if (!SendOnChannel(kLiveSignalChannel, lifetime, {})) {
      data_sent_ms_ = data_clock_->NowMs(); // no path carries it now: try again a keepalive later
    }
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
  // Any thread (the paths' I/O for a message): the outbox takes them to the owner. Live's own signals' channel is the
  // session's work, never the product's data.
  data_->SetHandlers(
      [events = events_](const LiveDataMessage& message) {
        if (message.channel == kLiveSignalChannel) {
          auto work = std::make_shared<LiveSessionWork>();
          work->what = LiveSessionWork::SignalMessage{message.stream_id, message.message};
          events.Emit(LiveEvent{live_event::Work{std::move(work)}});
          return;
        }
        events.Emit(LiveEvent{live_event::DataMessage{message}});
      },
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

// --- Signals inside the session (live-products LP002) ------------------------------------------------------------------

void LiveSession::Remove(LiveParticipantId who) { // by value: see the header
  // MC005 2: one not watched yet has no leave to report, so its stream goes here (a watched one's goes with its leave).
  if (participants_.Remove(who) && relay_path_) {
    (void)relay_path_->DropParticipant(who);
  }
  ChooseVideo(); // the next in the wish takes their place
  if (in_band_) {
    in_band_->Forget(who); // a rejoin is a new admission: its numbers start over
  }
}

void LiveSession::StartInBand(LiveInBandSpec spec, std::function<void(Roe<void>)> seated) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (in_band_) {
    seated(Error("session " + session_id_ + " signals in band already"));
    return;
  }
  if (!spec.clock || !spec.seat_ports || spec.signing_key.empty() || spec.key.empty() || spec.self.empty()) {
    seated(Error("an in-band session needs its device, its signing key, its key, its seat's ports and a clock"));
    return;
  }
  if (spec.public_key.size() != kLiveIdentityKeyBytes || spec.join_note.size() > kLiveJoinNoteMax) {
    seated(Error("an in-band session needs its ML-DSA-65 public key, and a join note of at most " +
                 std::to_string(kLiveJoinNoteMax) + " bytes"));
    return;
  }
  in_band_ = std::make_unique<LiveInBand>(*this, std::move(spec));
  const LiveInBandSpec& s = in_band_->Spec();
  SetSelf(s.self);
  keys_->Install(s.key_epoch, s.key, s.clock->NowMs());
  data_->Enable(kLiveSignalChannel);
  LiveRelayPathSpec relay;
  relay.frame_context = s.frame_context.empty() ? "live-session|" + session_id_ : s.frame_context;
  relay.send = s.send;
  relay.seat_ports = s.seat_ports;
  relay.signals = in_band_.get();
  relay.clock = s.clock;
  LiveRelayPath& path = OpenRelayPath(std::move(relay));
  path.SetHost(in_band_.get());
  LiveRelayPathPorts ports;
  ports.self = [self = s.self]() { return std::optional<LiveParticipantId>(self); };
  path.SetPorts(std::move(ports));
  // The seat's and the path's own timers come back as the session's work, through the product's runner (LS006).
  path.SetOutbox(events_.For<LiveRelayPathEvent>([](LiveRelayPathEvent event) {
    auto work = std::make_shared<LiveSessionWork>();
    work->what = std::move(event);
    return LiveEvent{live_event::Work{std::move(work)}};
  }));
  relay_seat_->SetOutbox(events_.For<LiveRelaySeatEvent>([](LiveRelaySeatEvent event) {
    auto work = std::make_shared<LiveSessionWork>();
    work->what = std::move(event);
    return LiveEvent{live_event::Work{std::move(work)}};
  }));
  LivePathFacts facts;
  facts.by = LivePathKind::RelaySeat;
  (void)StepPath(LivePathEvent::RelayAttach, facts);
  LiveSeatAttach at;
  at.target = s.relay;
  at.epoch = s.key_epoch;
  at.key = s.key;
  TakeSeat(std::move(at), std::move(seated));
}

Roe<void> LiveSession::AdmitJoiner(const LiveParticipantId& who) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (!in_band_) {
    return Error("session " + session_id_ + " does not signal in band: no joiner to admit");
  }
  return in_band_->AdmitJoiner(who);
}

size_t LiveSession::UnaskedJoiners() const {
  return in_band_ ? in_band_->Unasked() : 0;
}

Roe<void> LiveSession::RefuseJoiner(const LiveParticipantId& who, const std::string& reason) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (!in_band_) {
    return Error("session " + session_id_ + " does not signal in band: no joiner to refuse");
  }
  return in_band_->RefuseJoiner(who, reason);
}

void LiveSession::OnSignal(const LiveParticipantId& from, const LiveSignal& signal) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  if (std::holds_alternative<LiveSeatNotice>(signal)) {
    if (relay_path_) {
      relay_path_->OnSignal(signal, relay_path_->Seated()); // the stream it announces is subscribed while seated
    }
    return;
  }
  if (const auto* keyframe = std::get_if<LiveKeyframeWanted>(&signal)) {
    if (keyframe->stream_id != 0 && keyframe->stream_id == local_stream_id_) {
      RequestKeyframe();
    }
    return;
  }
  events_.Emit(LiveEvent{live_event::Signal{from, signal}}); // a seat's trouble, caps: the product's
}

void LiveSession::Run(LiveSessionWork& work) {
  PP_ASSERT_ON_OWNER(kMediaSessionsOwner);
  std::visit(
      [this](auto& w) {
        using W = std::decay_t<decltype(w)>;
        if constexpr (std::is_same_v<W, LiveRelaySeatEvent>) {
          if (relay_path_) {
            relay_path_->OnSeatEvent(w);
          }
        } else if constexpr (std::is_same_v<W, LiveRelayPathEvent>) {
          RunRelayPathEvent(w);
        } else if constexpr (std::is_same_v<W, LiveSessionWork::SignalMessage>) {
          if (in_band_) {
            in_band_->OnMessage(w.stream_id, w.message);
          }
        } else if constexpr (std::is_same_v<W, LiveSessionWork::Ask>) {
          if (in_band_) {
            in_band_->RunAsk();
          }
        } else {
          static_assert(!sizeof(W), "run every kind of the session's work");
        }
      },
      work.what);
}

void LiveSession::RunRelayPathEvent(LiveRelayPathEvent& event) {
  if (!relay_path_) {
    return;
  }
  std::visit(
      [this](auto& e) {
        using E = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<E, live_relay_path_event::AttachWaitDue>) {
          (void)relay_path_->OnAttachWaitDue(e); // an in-band session names its seat: it never waits to be told one
        } else if constexpr (std::is_same_v<E, live_relay_path_event::RetryDue>) {
          relay_path_->OnReattachRetry(relay_path_->OnRetryDue(e));
        } else if constexpr (std::is_same_v<E, live_relay_path_event::AnnounceDue>) {
          relay_path_->OnAnnounceDue(e, relay_path_->Seated() && engine_handle_->Runs(), local_stream_id_);
        } else if constexpr (std::is_same_v<E, live_relay_path_event::LivenessDue>) {
          (void)relay_path_->OnLivenessDue(e, path_.Is(LiveSessionPath::State::Live));
        } else if constexpr (std::is_same_v<E, live_relay_path_event::Continue>) {
          relay_path_->OnContinue(e);
        } else {
          static_assert(!sizeof(E), "run every LiveRelayPathEvent");
        }
      },
      event);
}

} // namespace pp::live
