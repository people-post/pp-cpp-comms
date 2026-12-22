#include "net_binding/AmpDirectChatTransport.h"

#include "net_binding/AmpLane.h"
#include "net_binding/PeerRpc.h"

#include "delivery/types/MessagingJson.h"
#include "delivery/types/MessagingLimits.h"
#include "amp/L3/ChannelPolicy.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>
#include "common/Logger.h"
#include "common/ValueJson.h"
#include "delivery/types/Names.h"

namespace pp::delivery {

namespace {

/** The whole send: the open (its reach included) and the peer's ack. */
constexpr auto kSendTimeout = std::chrono::milliseconds(4000);

std::vector<uint8_t> JsonToBody(const std::string& json_utf8) {
  return std::vector<uint8_t>(json_utf8.begin(), json_utf8.end());
}

} // namespace

struct AmpDirectChatTransport::Impl {
  std::mutex handler_mutex;
  InboundHandler inbound;
  std::atomic<bool> stopped{true};
  std::unique_ptr<PeerRpcServer> server;

  /** A peer's envelope (on the worker): acked first, then handed on, as released peers expect the ack. */
  void Serve(const std::vector<uint8_t>& body, const std::string& remote_peer_id,
             const std::shared_ptr<PeerRpcReply>& reply) {
    if (stopped.load(std::memory_order_acquire)) {
      return;
    }
    const std::string json_utf8(body.begin(), body.end());
    auto root = TryParseObject(json_utf8);
    if (!root) {
      return;
    }
    auto envelope = ParseRelayEnvelope(*root);
    if (!envelope) {
      return;
    }
    InboundHandler handler;
    {
      std::lock_guard lock(handler_mutex);
      handler = inbound;
    }
    static const std::string kAck = R"({"ok":true})";
    reply->Send(JsonToBody(kAck));
    reply->Close();
    if (handler) {
      handler(std::move(*envelope), remote_peer_id);
    }
  }
};

pp::amp::ChannelPolicy AmpDirectChatTransport::OpenPolicy() {
  // Chat shares by weight, after a call's audio and control (pp-specs traffic-classes TC001).
  pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy();
  policy.traffic = AmpTrafficClassOf(kLane);
  return policy;
}

pp::amp::ChannelPolicy AmpDirectChatTransport::InboundPolicy() {
  return amp::InboundReplyPolicy(OpenPolicy());
}

AmpDirectChatTransport::AmpDirectChatTransport(std::shared_ptr<PeerPort> port, WorkerPost post_worker)
    : impl_(std::make_shared<Impl>()), port_(std::move(port)), post_worker_(std::move(post_worker)) {
  std::weak_ptr<Impl> weak = impl_;
  impl_->server = std::make_unique<PeerRpcServer>(
      PeerRpcServer::Options{.inbound_policy = InboundPolicy(),
                             .handler =
                                 [weak](std::vector<std::vector<uint8_t>> frames, const std::string& remote_peer_id,
                                        std::shared_ptr<PeerRpcReply> reply) {
                                   if (auto impl = weak.lock()) {
                                     impl->Serve(frames.front(), remote_peer_id, reply);
                                   }
                                 },
                             .post_worker = post_worker_});
}

AmpDirectChatTransport::~AmpDirectChatTransport() {
  Stop();
}

void AmpDirectChatTransport::Start() {
  if (started_ || !port_) {
    return;
  }
  started_ = true;
  impl_->stopped.store(false, std::memory_order_release);
  if (!impl_->server->Attach(port_)) {
    // Sends still go: another server of the protocol on this node answers its peers (a probe's own).
    logging::getLogger("AmpDirectChatTransport").warning << "chat is served by another port on this node";
  }
}

void AmpDirectChatTransport::Stop() {
  // Idempotent: the destructor Stops again, after the mesh went (the port is detached then: nothing to undo).
  if (!started_) {
    return;
  }
  started_ = false;
  impl_->stopped.store(true, std::memory_order_release);
  impl_->server->Stop();
  std::lock_guard lock(impl_->handler_mutex);
  impl_->inbound = nullptr;
}

void AmpDirectChatTransport::SetInboundHandler(InboundHandler handler) {
  std::lock_guard lock(impl_->handler_mutex);
  impl_->inbound = std::move(handler);
}

void AmpDirectChatTransport::SetTargets(PeerTargets targets) {
  targets_ = std::move(targets);
}

DirectSendFailure AmpDirectChatTransport::WrapOpenFailure(const pp::amp::PortOpenFailure& open) {
  using pp::amp::PortOpenErr;
  // The mesh's reach names its own failure in the message ("… [DialInBackoff]"): the finer code where it says one.
  const auto says = [&open](const char* name) { return open.message.find(name) != std::string::npos; };
  DirectSendErr code = DirectSendErr::Generic;
  switch (open.GetCode()) {
    case PortOpenErr::NoAddress:
      code = DirectSendErr::NoAddress;
      break;
    case PortOpenErr::Busy:
      code = says("[DialInBackoff]") ? DirectSendErr::DialInBackoff : DirectSendErr::DialBusy;
      break;
    case PortOpenErr::Unreachable:
    case PortOpenErr::Timeout:
      code = says("[TransportFailed]") ? DirectSendErr::TransportFailed : DirectSendErr::NoAnswer;
      break;
    case PortOpenErr::HandshakeFailed:
      code = DirectSendErr::Refused;
      break;
    case PortOpenErr::Refused:
    case PortOpenErr::RefusedNoHandler:
    case PortOpenErr::LinkGone:
      code = DirectSendErr::ChannelFailed;
      break;
    case PortOpenErr::VersionMismatch:
      code = DirectSendErr::VersionMismatch;
      break;
    case PortOpenErr::Ok:
      code = DirectSendErr::Generic;
      break;
  }
  return DirectSendFailure::Of(code, ::pp::detail::AppendFrom("amp direct chat: open failed", "open", open.message));
}

std::string AmpDirectChatTransport::ReachableKey(const std::string& key) const {
  // The guest's reads: what the io lane published while the host publishes link state, so the send path never waits for
  // its turn.
  return port_ ? targets_.Pick(port_->Guest(), key) : std::string();
}

bool AmpDirectChatTransport::IsPeerConnected(const std::string& peer_key) const {
  const std::optional<pp::amp::AmpGuest> guest = port_ ? port_->Guest() : std::nullopt;
  if (!guest || peer_key.empty()) {
    return false;
  }
  for (const std::string& peer_id : targets_.PeerIdsOf(peer_key)) {
    if (guest->IsConnected(peer_id)) {
      return true;
    }
  }
  return false;
}

bool AmpDirectChatTransport::IsPeerReachable(const std::string& peer_identity_value) const {
  return !ReachableKey(peer_identity_value).empty();
}

void AmpDirectChatTransport::SendEnvelopeAsync(const std::string& peer_account_id, const RelayEnvelope& envelope,
                                               std::function<void(DirectSendRoe)> on_done) {
  const auto finish = [on_done = std::move(on_done)](DirectSendRoe value) {
    if (on_done) {
      on_done(std::move(value));
    }
  };
  if (!started_) {
    finish(DirectSendFailure::Of(DirectSendErr::NotStarted, "amp direct chat service not started"));
    return;
  }
  const std::string peer_id = ReachableKey(peer_account_id);
  if (peer_id.empty()) {
    finish(DirectSendFailure::Of(DirectSendErr::NoAddress, "Peer-direct endpoint not registered"));
    return;
  }
  PeerRpcRequest request{.peer_id = peer_id,
                         .reach = targets_.ReachOf(peer_account_id, peer_id),
                         .frames = {JsonToBody(DumpJson(RelayEnvelopeToJson(envelope)))},
                         .timeout = kSendTimeout};
  std::weak_ptr<Impl> weak = impl_;
  // Any answer is the peer's ack.
  AskPeer(port_, std::move(request), [weak, finish](PeerRpcRoe answer) {
    auto impl = weak.lock();
    if (!impl || impl->stopped.load(std::memory_order_acquire)) {
      finish(DirectSendFailure::Of(DirectSendErr::NotStarted, "amp direct chat service stopped"));
      return;
    }
    if (answer) {
      finish(DirectSendRoe());
      return;
    }
    const PeerRpcFailure& failure = answer.error();
    switch (failure.GetCode()) {
      case PeerRpcErr::NotOpened:
        finish(failure.open ? WrapOpenFailure(*failure.open)
                            : DirectSendFailure::Of(DirectSendErr::ChannelFailed, failure.message));
        return;
      case PeerRpcErr::NotSent:
        finish(DirectSendFailure::Of(
            DirectSendErr::ChannelFailed,
            ::pp::detail::AppendFrom("Failed to send direct chat envelope", "rpc", failure.message)));
        return;
      case PeerRpcErr::NoAnswer:
      case PeerRpcErr::TimedOut:
        finish(DirectSendFailure::Of(DirectSendErr::NotConfirmed,
                                     ::pp::detail::AppendFrom("amp direct chat: no ack", "rpc", failure.message)));
        return;
    }
  });
}

} // namespace pp::delivery
