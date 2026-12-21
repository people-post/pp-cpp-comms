#include "live/hub/LiveInBand.h"

#include "live/hub/LiveSession.h"
#include "common/Utilities.h"
#include "common/LogText.h"

#include <algorithm>
#include <utility>

namespace pp::live {

LiveInBand::LiveInBand(LiveSession& session, LiveInBandSpec spec) : session_(session), spec_(std::move(spec)) {
  redirectLogger("LiveInBand");
}

// --- Out ---------------------------------------------------------------------------------------------------------------

uint32_t LiveInBand::NextNumber(const LiveSignalKind kind) {
  // Above the last this device sent, and at least the wall clock's seconds: a device that restarts (its last numbers
  // gone with it) goes on above what the others took, unless it sent more than one signal of a kind a second before.
  const auto seconds = static_cast<uint32_t>(std::max<int64_t>(0, util::NowUnixMs() / 1000));
  uint32_t& last = last_out_[kind];
  last = std::max(last + 1, seconds);
  return last;
}

bool LiveInBand::SendSigned(const LiveParticipantId& to, const LiveInBandBody& body) {
  const LiveSignalKind kind = *InBandKindOf(body);
  LiveInBandSignal out{NextNumber(kind), to, body};
  auto unsigned_message = EncodeLiveSignalUnsigned(out);
  if (!unsigned_message) {
    log().warning << "in-band signal refused: " << unsigned_message.error().message
                  << " session=" << pp::logging::LogId(session_.Id());
    return false;
  }
  auto message = SignLiveSignal(session_.Id(), spec_.signing_key, std::move(*unsigned_message));
  if (!message) {
    log().warning << "in-band signal not signed: " << message.error().message
                  << " session=" << pp::logging::LogId(session_.Id());
    return false;
  }
  if (auto sent = session_.SendSignalMessage(LiveSignalLifetimeMs(kind), *message); !sent) {
    log().info << "in-band signal not sent: " << sent.error().message
               << " session=" << pp::logging::LogId(session_.Id());
    return false;
  }
  return true;
}

void LiveInBand::Send(const LiveSessionId& session, const std::vector<LiveParticipantId>& to, LiveSignal signal) {
  if (!InBandKindOf(signal)) {
    log().info << "not sent in band: " << LiveSignalName(signal) << " session=" << pp::logging::LogId(session);
    return;
  }
  const std::vector<LiveParticipantId> addressees = to.empty() ? std::vector<LiveParticipantId>{{}} : to;
  const LiveInBandBody body{std::move(signal)};
  for (const LiveParticipantId& who : addressees) {
    (void)SendSigned(who, body);
  }
}

void LiveInBand::AskSoon() {
  if (ask_due_) {
    return;
  }
  ask_due_ = true;
  auto work = std::make_shared<LiveSessionWork>();
  work->what = LiveSessionWork::Ask{};
  session_.Outbox().Emit(LiveEvent{live_event::Work{std::move(work)}});
}

void LiveInBand::RunAsk() {
  if (!ask_due_) {
    return;
  }
  ask_due_ = false;
  if (LiveRelayPath* path = session_.RelayPath(); !path || !path->Seated()) {
    return; // the seat going live asks (a publisher announced in the attach's reply comes before it)
  }
  auto key = EncodeLiveIdentityKey(LiveIdentityKey{spec_.self, spec_.public_key});
  if (!key) {
    log().warning << "identity key not sent: " << key.error().message
                  << " session=" << pp::logging::LogId(session_.Id());
    return;
  }
  if (auto sent = session_.SendSignalMessage(LiveSignalLifetimeMs(LiveSignalKind::IdentityKey), *key); !sent) {
    log().info << "identity key not sent: " << sent.error().message << " session=" << pp::logging::LogId(session_.Id());
    return;
  }
  if (SendSigned({}, LiveJoinAsk{spec_.join_note})) {
    log().debug << "identity key and join ask sent session=" << pp::logging::LogId(session_.Id());
  }
}

// --- In ----------------------------------------------------------------------------------------------------------------

void LiveInBand::Refuse(const std::string& why) {
  ++refused_;
  log().info << "in-band signal refused: " << why << " session=" << pp::logging::LogId(session_.Id());
}

void LiveInBand::OnMessage(const uint32_t stream_id, const std::span<const uint8_t> message) {
  if (message.empty()) {
    return; // a keepalive (LiveKeepaliveMs): its frame said its sender is there
  }
  if (IsLiveIdentityKeyMessage(message)) {
    OnIdentityKey(stream_id, message);
    return;
  }
  const LiveParticipant* sender = session_.Participants().FindByStream(stream_id);
  if (!sender || !sender->InSession()) {
    if (joiners_.contains(stream_id)) {
      OnJoinerMessage(stream_id, message);
    } else if (heard_.contains(stream_id)) {
      auto& early = early_[stream_id]; // read once its identity key comes
      if (early.size() == kMaxEarly) {
        early.erase(early.begin());
      }
      early.emplace_back(message.begin(), message.end());
    } else {
      Refuse("from a stream no admitted participant publishes");
    }
    return;
  }
  if (sender->IdentityKey().empty()) {
    Refuse("from " + sender->Id() + ", whose identity key is not known");
    return;
  }
  auto read = DecodeLiveSignal(message);
  if (!read) {
    Refuse(read.error().message);
    return;
  }
  if (!VerifyLiveSignal(session_.Id(), sender->IdentityKey(), *read)) {
    Refuse("a signature that is not " + sender->Id() + "'s");
    return;
  }
  const LiveInBandSignal& in = read->signal;
  if (!in.to.empty() && in.to != spec_.self) {
    return; // for someone else (everyone reads every in-band message)
  }
  const LiveSignalKind kind = *InBandKindOf(in.body);
  uint32_t& last = last_in_[{sender->Id(), kind}];
  if (in.number <= last) {
    Refuse("number " + std::to_string(in.number) + " from " + sender->Id() + " not above " + std::to_string(last));
    return;
  }
  if (std::holds_alternative<LiveJoinAsk>(in.body)) {
    last = in.number; // an admitted member's ask again, for whoever came after it: nothing for this device
    return;
  }
  if (const auto* refused = std::get_if<LiveJoinRefused>(&in.body)) {
    if (in.to.empty()) {
      Refuse("a join refusal from " + sender->Id() + " naming no joiner");
      return;
    }
    last = in.number;
    ++taken_;
    session_.Outbox().Emit(LiveEvent{live_event::JoinRefused{sender->Id(), refused->reason}});
    return;
  }
  const LiveSignal& signal = std::get<LiveSignal>(in.body);
  // Who may send it: a seat notice only for the sender's own stream; a refusal only from the group's owner (P4: none
  // before it).
  if (const auto* notice = std::get_if<LiveSeatNotice>(&signal); notice && notice->stream_id != stream_id) {
    Refuse("a seat notice from " + sender->Id() + " for a stream not theirs");
    return;
  }
  if (std::holds_alternative<LiveSeatRefused>(signal)) {
    Refuse("a refusal: only the group's owner may send one (live-products P4)");
    return;
  }
  last = in.number;
  ++taken_;
  session_.OnSignal(sender->Id(), signal);
}

// --- Joining -----------------------------------------------------------------------------------------------------------

void LiveInBand::OnPublisher(const uint32_t stream_id, const bool joined) {
  if (stream_id == 0 || stream_id == LocalStream()) {
    return;
  }
  if (!joined) {
    joiners_.erase(stream_id);
    StopHearing(stream_id);
    return;
  }
  AskSoon(); // one who came later hears this device ask too (it may not know this device's key)
  if (const LiveParticipant* publisher = session_.Participants().FindByStream(stream_id);
      publisher && publisher->InSession()) {
    return; // taken whole already
  }
  // Someone the link did not name: its signals alone, from its first (its identity key, sent before we subscribed).
  if (heard_.insert(stream_id).second) {
    session_.Data()->FromFirst(stream_id, kLiveSignalChannel);
    if (const auto& channel = session_.FrameChannel()) {
      channel->HearSignalsOf(stream_id);
    }
    log().info << "hear a joiner's signals stream=" << stream_id << " session=" << pp::logging::LogId(session_.Id());
  }
  if (LiveRelaySeat* seat = session_.RelaySeat()) {
    seat->SubscribeData(stream_id, kLiveSignalChannel); // again after a reattach: the relay announces the set anew
  }
}

void LiveInBand::StopHearing(const uint32_t stream_id, const bool admitted) {
  early_.erase(stream_id);
  if (heard_.erase(stream_id) == 0) {
    return;
  }
  if (const auto& channel = session_.FrameChannel()) {
    channel->StopHearingSignalsOf(stream_id);
  }
  if (admitted) {
    return; // taken whole from now (its signals' counts go on)
  }
  if (LiveRelaySeat* seat = session_.RelaySeat()) {
    seat->UnsubscribeData(stream_id, kLiveSignalChannel);
  }
  session_.Data()->Forget(stream_id);
}

void LiveInBand::OnIdentityKey(const uint32_t stream_id, const std::span<const uint8_t> message) {
  auto key = DecodeLiveIdentityKey(message);
  if (!key) {
    Refuse(key.error().message);
    return;
  }
  if (session_.StreamIdOf(key->id) != stream_id) {
    Refuse("an identity key for " + key->id + " on a stream not computed from it");
    return;
  }
  if (refused_ids_.contains(key->id)) {
    Refuse("an identity key from " + key->id + ", refused in this session");
    StopHearing(stream_id); // it will not be asked about: nobody waits for it
    return;
  }
  if (const LiveParticipant* admitted = session_.Find(key->id); admitted && admitted->InSession()) {
    if (admitted->IdentityKey() != key->public_key) {
      Refuse("a second key for " + key->id + ", admitted with another");
    }
    return; // its key again, for whoever came after it
  }
  if (const auto held = joiners_.find(stream_id); held != joiners_.end()) {
    if (held->second.id != key->id || held->second.key != key->public_key) {
      Refuse("a second key for " + key->id + ", whose key is held");
    }
    return;
  }
  if (!heard_.contains(stream_id)) {
    Refuse("an identity key on a stream the relay did not announce");
    return;
  }
  if (joiners_.size() >= kMaxJoiners) {
    Refuse("an identity key from " + key->id + ": " + std::to_string(kMaxJoiners) + " joiners held already");
    return;
  }
  joiners_.emplace(stream_id, Joiner{key->id, std::move(key->public_key)});
  if (const auto early = early_.find(stream_id); early != early_.end()) {
    const std::vector<std::vector<uint8_t>> held = std::move(early->second);
    early_.erase(early);
    for (const auto& early_message : held) {
      if (!joiners_.contains(stream_id)) {
        break; // decided meanwhile
      }
      OnJoinerMessage(stream_id, early_message);
    }
  }
}

void LiveInBand::OnJoinerMessage(const uint32_t stream_id, const std::span<const uint8_t> message) {
  Joiner& joiner = joiners_.at(stream_id);
  auto read = DecodeLiveSignal(message);
  if (!read) {
    Refuse(read.error().message);
    return;
  }
  if (!VerifyLiveSignal(session_.Id(), joiner.key, *read)) {
    Refuse("a signature that is not " + joiner.id + "'s identity key's");
    return;
  }
  const LiveInBandSignal& in = read->signal;
  if (const auto* refused = std::get_if<LiveJoinRefused>(&in.body); refused && in.to == spec_.self) {
    // One this device has not admitted (a member it heard ask) refuses it: with the key it introduced itself with.
    if (joiner.refused_us) {
      return;
    }
    joiner.refused_us = true;
    ++taken_;
    session_.Outbox().Emit(LiveEvent{live_event::JoinRefused{joiner.id, refused->reason}});
    return;
  }
  const auto* ask = std::get_if<LiveJoinAsk>(&in.body);
  if (!ask || !in.to.empty()) {
    Refuse("from " + joiner.id + ", not admitted: only its join ask, or a refusal to this device, is read");
    return;
  }
  if (in.number <= joiner.last_ask) {
    Refuse("number " + std::to_string(in.number) + " from " + joiner.id + " not above " +
           std::to_string(joiner.last_ask));
    return;
  }
  joiner.last_ask = in.number;
  if (joiner.asked) {
    return; // asked again, for whoever came after: the product heard it once
  }
  joiner.asked = true;
  ++taken_;
  log().info << "join asked by " << pp::logging::LogId(joiner.id) << " session=" << pp::logging::LogId(session_.Id());
  session_.Outbox().Emit(LiveEvent{live_event::JoinAsked{joiner.id, ask->note}});
}

size_t LiveInBand::Unasked() const {
  size_t unasked = 0;
  for (const uint32_t stream : heard_) {
    const auto held = joiners_.find(stream);
    unasked += held == joiners_.end() || !held->second.asked ? 1 : 0;
  }
  return unasked;
}

Roe<void> LiveInBand::AdmitJoiner(const LiveParticipantId& who) {
  const auto it = std::find_if(joiners_.begin(), joiners_.end(),
                               [&who](const auto& held) { return held.second.id == who && held.second.asked; });
  if (it == joiners_.end()) {
    return Error("no join ask from " + who + " in session " + session_.Id());
  }
  const uint32_t stream_id = it->first;
  Joiner joiner = std::move(it->second);
  joiners_.erase(it);
  session_.Admit(who);
  if (auto keyed = session_.SetIdentityKey(who, std::move(joiner.key)); !keyed) {
    session_.Remove(who);
    return keyed;
  }
  last_in_[{who, LiveSignalKind::JoinAsk}] = joiner.last_ask; // its ask again is not new
  if (LiveRelayPath* path = session_.RelayPath()) {
    path->SyncSubscriptions(path->Seated()); // its streams, whole
  }
  StopHearing(stream_id, true);
  log().info << "joiner admitted " << pp::logging::LogId(who) << " session=" << pp::logging::LogId(session_.Id());
  return {};
}

Roe<void> LiveInBand::RefuseJoiner(const LiveParticipantId& who, const std::string& reason) {
  const auto it =
      std::find_if(joiners_.begin(), joiners_.end(), [&who](const auto& held) { return held.second.id == who; });
  if (it == joiners_.end()) {
    return Error("no joiner " + who + " held in session " + session_.Id());
  }
  const uint32_t stream_id = it->first;
  joiners_.erase(it);
  StopHearing(stream_id);
  refused_ids_.insert(who);
  (void)SendSigned(who, LiveJoinRefused{reason});
  log().info << "joiner refused " << pp::logging::LogId(who) << " session=" << pp::logging::LogId(session_.Id());
  return {};
}

void LiveInBand::Forget(const LiveParticipantId& who) {
  for (auto it = last_in_.begin(); it != last_in_.end();) {
    it = it->first.first == who ? last_in_.erase(it) : std::next(it);
  }
}

// --- The seat ----------------------------------------------------------------------------------------------------------

Roe<void> LiveInBand::LoadKey(LiveSeatAttach& at) {
  if (spec_.key.empty()) {
    return Error("no session key");
  }
  at.epoch = spec_.key_epoch;
  at.key = spec_.key;
  return {};
}

mesh::MediaRelayAttachRequest LiveInBand::SeatRequest(const LiveSeatNotice& target) {
  mesh::MediaRelayAttachRequest request =
      LiveRelaySeat::Request(spec_.role, session_.Id(), spec_.participants, spec_.up_bps, spec_.down_bps,
                             target.relay_peer_id, target.relay_addr);
  request.quote.publishers = true; // who publishes: a joiner the link did not name is heard (joining in band)
  return request;
}

std::string LiveInBand::RelayAddr(const std::string& relay) {
  return relay == spec_.relay.relay_peer_id ? spec_.relay.relay_addr : std::string{};
}

uint32_t LiveInBand::LocalStream() {
  return session_.StreamIdOf(spec_.self);
}

Roe<void> LiveInBand::Admits(const LiveSeatAttach& /*at*/) {
  if (session_.Path().Is(LiveSessionPath::State::Stopped)) {
    return Error("the session stopped");
  }
  return {};
}

Roe<void> LiveInBand::StartEngine(MediaPacketSendFn send) {
  return session_.StartEngineFor(LivePathKind::RelaySeat, std::move(send));
}

void LiveInBand::StopEngine(const char* why) {
  log().info << "engine stops: " << (why ? why : "") << " session=" << pp::logging::LogId(session_.Id());
  session_.StopEngine();
}

void LiveInBand::OnSeatLive(const LiveSeatAttach& /*at*/, const bool /*fresh*/) {
  LivePathFacts facts;
  facts.by = LivePathKind::RelaySeat;
  facts.media_live = true;
  (void)session_.StepPath(LivePathEvent::Seated, facts);
  if (LiveRelayPath* path = session_.RelayPath()) {
    path->StartLivenessWatch();
  }
  AskSoon(); // asks once it can be heard
}

void LiveInBand::OnReattaching(const int attempt) {
  if (attempt == 1) {
    LivePathFacts facts;
    facts.by = LivePathKind::RelaySeat;
    (void)session_.StepPath(LivePathEvent::SeatLost, facts);
  }
}

void LiveInBand::OnReattached() {
  LivePathFacts facts;
  facts.by = LivePathKind::RelaySeat;
  facts.media_live = true;
  (void)session_.StepPath(LivePathEvent::Seated, facts);
}

Error LiveInBand::Failure(const LiveErrorCode code) {
  return Error(LiveErrorCodeName(code));
}

} // namespace pp::live
