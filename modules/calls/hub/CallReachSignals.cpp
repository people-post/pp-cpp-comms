#include "calls/hub/CallReachSignals.h"

#include "calls/CallLiveSignalWire.h"

#include "live/hub/LiveConnectDiag.h"
#include "calls/CallControlCodec.h"
#include "live/LiveMobility.h"

#include "calls/types/Names.h"
#include "common/LogText.h"

namespace pp::calls {

CallReachSignals::CallReachSignals(CallControlClient& control) : control_(control) {
  redirectLogger("CallReachSignals");
}

void CallReachSignals::SetCallPorts(CallPorts ports) {
  call_ = std::move(ports);
  LiveReachSignaling::DevicePorts device;
  device.local_listen_addrs = call_.local_listen_addrs;
  device.local_peer_id = call_.local_peer_id;
  device.may_learn_our_address = call_.may_learn_our_address;
  device.register_listen = call_.register_listen;
  signals_.SetDevicePorts(std::move(device));
}

void CallReachSignals::SetMeshPorts(MeshPorts ports) {
  signals_.SetNetworkPorts(std::move(ports));
}

std::optional<LiveSessionId> CallReachSignals::ActiveSession() const {
  if (const auto active = ActivePairParticipant()) {
    return active->first;
  }
  return std::nullopt;
}

bool CallReachSignals::SendRelayHint(const LiveRelayHint& hint) {
  auto target = ActivePairParticipant();
  if (!target) {
    return false;
  }
  CallCircuitR1Detail detail;
  detail.call_id = target->first;
  detail.circuit_r1 = hint.relay;
  auto encoded = CallControlCodec::EncodeCircuitR1(detail);
  if (!encoded) {
    return false;
  }
  if (auto sent = control_.SendDirect(target->second, CallControlType::CallCircuitR1, *encoded, ""); !sent) {
    log().warning << "CallCircuitR1 send failed call_id=" << pp::logging::LogId(target->first)
                  << " err=" << sent.error().message;
    return false;
  }
  log().info << "CallCircuitR1 sent call_id=" << pp::logging::LogId(target->first)
             << " peer=" << pp::logging::LogId(target->second) << " r1=" << hint.relay;
  return true;
}

std::optional<std::pair<std::string, std::string>> CallReachSignals::ActivePairParticipant() const {
  const auto call_id = call_.active_call_id ? call_.active_call_id() : std::nullopt;
  if (!call_id || call_id->empty() || !call_.pair_participant) {
    return std::nullopt;
  }
  auto peer = call_.pair_participant(*call_id);
  if (!peer || peer->empty()) {
    return std::nullopt;
  }
  return std::make_pair(*call_id, *peer);
}

bool CallReachSignals::IsActiveCall(const std::string& call_id) const {
  const auto active = call_.active_call_id ? call_.active_call_id() : std::nullopt;
  return active && *active == call_id;
}

Roe<void> CallReachSignals::SendPunch(const bool offer, const LivePunchSignal& signal) {
  auto target = ActivePairParticipant();
  if (!target) {
    return Error("signaling punch: no active call's pair participant");
  }
  // Live's punch on calls' wire (call_punch_offer / call_punch_answer).
  LivePunch punch;
  punch.offer = offer;
  punch.epoch_id = signal.epoch_id;
  punch.window_ms = signal.window_ms;
  punch.addrs = signal.addrs;
  punch.peer_id = signal.peer_id;
  auto wire = EncodeCallLiveSignal(target->first, {}, target->second, punch);
  if (!wire) {
    return wire.error();
  }
  if (auto sent = control_.SendDirect(target->second, wire->type, wire->detail_json, wire->display); !sent) {
    return sent.error();
  }
  log().info << (offer ? "CallPunchOffer" : "CallPunchAnswer") << " sent call_id=" << pp::logging::LogId(target->first)
             << " peer=" << pp::logging::LogId(target->second) << " epoch=" << signal.epoch_id;
  return {};
}

void CallReachSignals::AnnounceCapsUpdate() {
  auto target = ActivePairParticipant();
  const auto caps = call_.local_caps ? call_.local_caps() : std::nullopt;
  if (!target || !caps) {
    return;
  }
  CallCapsUpdateDetail detail;
  detail.call_id = target->first;
  if (call_.local_identity) {
    detail.identity = call_.local_identity();
  }
  detail.caps = *caps;
  auto encoded = CallControlCodec::EncodeCapsUpdate(detail);
  if (!encoded) {
    return;
  }
  if (auto sent = control_.SendDirect(target->second, CallControlType::CallCapsUpdate, *encoded, ""); !sent) {
    log().warning << "caps update send failed call_id=" << pp::logging::LogId(target->first)
                  << " err=" << sent.error().message;
    return;
  }
  log().info << "caps update sent call_id=" << pp::logging::LogId(target->first)
             << " mobility=" << MobilityClassWire(detail.caps.mobility);
}

Roe<void> CallReachSignals::HandleInboundCircuitR1(const std::string& detail_json) {
  auto decoded = CallControlCodec::DecodeCircuitR1(detail_json);
  if (!decoded) {
    return decoded.error();
  }
  if (!IsActiveCall(decoded->call_id)) {
    log().info << "CallCircuitR1 ignored; no matching active call call_id=" << pp::logging::LogId(decoded->call_id)
               << " r1=" << decoded->circuit_r1;
    return {};
  }
  log().info << "CallCircuitR1 inbound call_id=" << pp::logging::LogId(decoded->call_id)
             << " r1=" << decoded->circuit_r1;
  if (LiveDiagBudget::Shared().Allow(decoded->call_id, LiveDiagEvent::Relay)) {
    LiveRelayLine("in", decoded->call_id, decoded->circuit_r1).Emit();
  }
  signals_.OnRelayHint(LiveRelayHint{decoded->circuit_r1});
  return {};
}

Roe<void> CallReachSignals::HandleInboundCapsUpdate(const std::string& detail_json,
                                                    const std::string& sender_identity) {
  auto decoded = CallControlCodec::DecodeCapsUpdate(detail_json);
  if (!decoded) {
    return decoded.error();
  }
  if (!IsActiveCall(decoded->call_id)) {
    return {}; // not our live call: nothing to re-plan
  }
  if (!decoded->identity.empty() && decoded->identity != sender_identity) {
    log().info << "caps update ignored: it names someone else call_id=" << pp::logging::LogId(decoded->call_id)
               << " from=" << pp::logging::LogId(sender_identity) << " names=" << pp::logging::LogId(decoded->identity);
    return {};
  }
  log().info << "caps update inbound call_id=" << pp::logging::LogId(decoded->call_id)
             << " mobility=" << MobilityClassWire(decoded->caps.mobility);
  if (call_.on_peer_caps) {
    call_.on_peer_caps(decoded->call_id, sender_identity, decoded->caps);
  }
  return {};
}

namespace {

LivePunchSignal SignalFromDetail(CallPunchDetail detail) {
  LivePunchSignal signal;
  signal.epoch_id = std::move(detail.epoch_id);
  signal.window_ms = detail.window_ms;
  signal.addrs = std::move(detail.addrs);
  signal.peer_id = std::move(detail.peer_id);
  return signal;
}

} // namespace

Roe<void> CallReachSignals::HandleInboundPunchOffer(const std::string& detail_json,
                                                    const std::string& sender_identity) {
  auto decoded = CallControlCodec::DecodePunch(detail_json);
  if (!decoded) {
    return decoded.error();
  }
  if (!IsActiveCall(decoded->call_id)) {
    log().info << "CallPunchOffer ignored; no matching active call call_id=" << pp::logging::LogId(decoded->call_id);
    return {};
  }
  if (LiveDiagBudget::Shared().Allow(decoded->call_id, LiveDiagEvent::Punch)) {
    LivePunchLine("offer_in", decoded->call_id, decoded->window_ms, decoded->addrs.size(), 0).Emit();
  }
  return signals_.OnPunchOffer(SignalFromDetail(std::move(*decoded)), sender_identity);
}

Roe<void> CallReachSignals::HandleInboundPunchAnswer(const std::string& detail_json) {
  auto decoded = CallControlCodec::DecodePunch(detail_json);
  if (!decoded) {
    return decoded.error();
  }
  if (IsActiveCall(decoded->call_id) && LiveDiagBudget::Shared().Allow(decoded->call_id, LiveDiagEvent::Punch)) {
    LivePunchLine("answer_in", decoded->call_id, decoded->window_ms, decoded->addrs.size(), 0).Emit();
  }
  return signals_.OnPunchAnswer(SignalFromDetail(std::move(*decoded)));
}

} // namespace pp::calls
