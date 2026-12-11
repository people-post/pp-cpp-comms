#include "live/hub/LiveInBand.h"

#include "live/hub/LiveSession.h"
#include "common/Utilities.h"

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

void LiveInBand::Send(const LiveSessionId& session, const std::vector<LiveParticipantId>& to, LiveSignal signal) {
  const std::optional<LiveSignalKind> kind = InBandKindOf(signal);
  if (!kind) {
    log().info << "not sent in band: " << LiveSignalName(signal) << " session=" << session;
    return;
  }
  const std::vector<LiveParticipantId> addressees = to.empty() ? std::vector<LiveParticipantId>{{}} : to;
  for (const LiveParticipantId& who : addressees) {
    LiveInBandSignal out{NextNumber(*kind), who, signal};
    auto unsigned_message = EncodeLiveSignalUnsigned(out);
    if (!unsigned_message) {
      log().warning << "in-band signal refused: " << unsigned_message.error().message << " session=" << session;
      continue;
    }
    auto message = SignLiveSignal(session, spec_.signing_key, std::move(*unsigned_message));
    if (!message) {
      log().warning << "in-band signal not signed: " << message.error().message << " session=" << session;
      continue;
    }
    if (auto sent = session_.SendSignalMessage(LiveSignalLifetimeMs(*kind), *message); !sent) {
      log().info << "in-band signal not sent: " << sent.error().message << " session=" << session;
    }
  }
}

// --- In ----------------------------------------------------------------------------------------------------------------

void LiveInBand::Refuse(const std::string& why) {
  ++refused_;
  log().info << "in-band signal refused: " << why << " session=" << session_.Id();
}

void LiveInBand::OnMessage(const uint32_t stream_id, const std::span<const uint8_t> message) {
  const LiveParticipant* sender = session_.Participants().FindByStream(stream_id);
  if (!sender || !sender->InSession()) {
    Refuse("from a stream no admitted participant publishes");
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
  const LiveSignalKind kind = *InBandKindOf(in.signal);
  uint32_t& last = last_in_[{sender->Id(), kind}];
  if (in.number <= last) {
    Refuse("number " + std::to_string(in.number) + " from " + sender->Id() + " not above " + std::to_string(last));
    return;
  }
  // Who may send it: a seat notice only for the sender's own stream; a refusal only from the group's owner (P4: none
  // before it).
  if (const auto* notice = std::get_if<LiveSeatNotice>(&in.signal); notice && notice->stream_id != stream_id) {
    Refuse("a seat notice from " + sender->Id() + " for a stream not theirs");
    return;
  }
  if (std::holds_alternative<LiveSeatRefused>(in.signal)) {
    Refuse("a refusal: only the group's owner may send one (live-products P4)");
    return;
  }
  last = in.number;
  ++taken_;
  session_.OnSignal(sender->Id(), in.signal);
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
  return LiveRelaySeat::Request(spec_.role, session_.Id(), spec_.participants, spec_.up_bps, spec_.down_bps,
                                target.relay_peer_id, target.relay_addr);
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
  log().info << "engine stops: " << (why ? why : "") << " session=" << session_.Id();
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
