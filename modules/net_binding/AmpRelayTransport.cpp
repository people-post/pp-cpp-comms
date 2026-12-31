#include "net_binding/AmpRelayTransport.h"

#include "core/error/AppError.h"
#include "amp/L3/ChannelPolicy.h"
#include "net_binding/AmpLane.h"
#include "peer_rpc/PeerRpc.h"

#include <memory>
#include <utility>
#include "common/ValueJson.h"
#include "net_binding/types/Names.h"

namespace pp::net_binding {

namespace {

Error NoAnswer(const Err::Network code, const std::string& why) {
  return AppError::Network(code, "Relay over Amp: " + why);
}

} // namespace

Roe<RelayAnswer> ReadRelayAmpAnswer(const std::string& frame) {
  auto root = TryParseObject(frame);
  if (!root) {
    return Error("Relay over Amp: the answer is not a JSON object");
  }
  const auto status = root->getIf<int64_t>("status");
  if (!status || *status < 100 || *status > 599) {
    return Error("Relay over Amp: the answer has no status");
  }
  Object body;
  if (const Object* given = root->getObject("body")) {
    body = *given;
  }
  if (auto code = root->getString("code"); code && !body.contains("code")) {
    body.set("code", *code);
  }
  return RelayAnswer{.status = static_cast<long>(*status), .body = DumpJson(body)};
}

pp::amp::ChannelPolicy RelayCallPolicy() {
  pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy(std::chrono::milliseconds(8000));
  policy.traffic = AmpTrafficClassOf(kRelayTransportLane);
  return policy;
}

AmpRelayTransport::AmpRelayTransport(std::shared_ptr<PeerPort> port, std::string relay_peer_id,
                                     std::vector<std::string> hints)
    : port_(std::move(port)), relay_peer_id_(std::move(relay_peer_id)), hints_(RelayDialHints(relay_peer_id_, hints)) {}

void AmpRelayTransport::RegisterHintsOnce() {
  std::call_once(hints_registered_, [this] {
    if (std::optional<pp::amp::AmpGuest> guest = port_->Guest(); guest && !hints_.empty()) {
      (void)guest->RegisterEndpoints(relay_peer_id_, hints_);
    }
  });
}

Roe<RelayAnswer> AmpRelayTransport::Call(const std::string_view op, const Object& body) {
  if (relay_peer_id_.empty()) {
    return AppError::Config(Err::Config::MissingKey, "Relay over Amp: no PeerId");
  }
  if (detached_.load(std::memory_order_acquire) || !port_) {
    return NoAnswer(Err::Network::Unreachable, "the mesh is not up");
  }
  Object request;
  request.set("op", std::string(op));
  request.set("body", body);
  const std::string request_json = DumpJson(request);
  if (request_json.size() > kMaxRelayAmpMessageBytes) {
    return AppError::Network(Err::Network::HttpRejected, "Relay over Amp: the request is over 256 KiB");
  }
  RegisterHintsOnce();

  // A worker thread waits; the mesh's driver runs the lane meanwhile.
  PeerRpcRoe answer =
      AskPeerAndWait(port_, PeerRpcRequest{.peer_id = relay_peer_id_,
                                           .reach = PeerReach::Full, // a relay of ours
                                           .frames = {std::vector<uint8_t>(request_json.begin(), request_json.end())},
                                           .timeout = answer_timeout_});
  if (!answer) {
    const PeerRpcFailure& failure = answer.error();
    switch (failure.GetCode()) {
      case PeerRpcErr::NotOpened:
        return NoAnswer(Err::Network::Unreachable, "no channel: " + failure.message);
      case PeerRpcErr::NotSent:
        return NoAnswer(Err::Network::Unreachable, "the request could not be sent: " + failure.message);
      case PeerRpcErr::NoAnswer:
        return NoAnswer(Err::Network::Unreachable, "the channel closed before an answer: " + failure.message);
      case PeerRpcErr::TimedOut:
        return NoAnswer(Err::Network::Timeout, "no answer in time");
    }
  }
  return ReadRelayAmpAnswer(std::string(answer.value().begin(), answer.value().end()));
}

} // namespace pp::net_binding
