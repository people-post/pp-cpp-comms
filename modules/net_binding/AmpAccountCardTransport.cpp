#include "net_binding/AmpAccountCardTransport.h"

#include "net_binding/AmpLane.h"
#include "net_binding/PeerRpc.h"

#include "amp/L3/ChannelPolicy.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>
#include "delivery/types/Names.h"

namespace pp::delivery {
namespace {

/** A card is about 14 KB: one round trip on a live link (the reach comes first, within the same time). */
constexpr auto kFetchTimeout = std::chrono::milliseconds(6000);

std::vector<uint8_t> Body(const std::string& json) {
  return std::vector<uint8_t>(json.begin(), json.end());
}

} // namespace

struct AmpAccountCardTransport::Impl {
  WorkerPost post_worker;
  std::mutex answer_mutex;
  Answer answer;
  std::atomic<bool> stopped{true};
  std::unique_ptr<PeerRpcServer> server;

  /** A peer's request (on the worker): the card, or not_available. */
  void Serve(const std::vector<uint8_t>& body, const std::string& remote_peer_id,
             const std::shared_ptr<PeerRpcReply>& reply) {
    if (stopped.load(std::memory_order_acquire)) {
      return;
    }
    AccountCardReply out{.error = "not_available"};
    auto request = DecodeAccountCardRequest(std::string(body.begin(), body.end()));
    Answer answer_fn;
    {
      std::lock_guard lock(answer_mutex);
      answer_fn = answer;
    }
    if (request && answer_fn) {
      out = answer_fn(*request, remote_peer_id);
    }
    reply->Send(Body(EncodeAccountCardReply(out)));
  }
};

pp::amp::ChannelPolicy AmpAccountCardTransport::OpenPolicy() {
  // Card exchange shares by weight, after a call's audio and control (pp-specs traffic-classes TC001).
  pp::amp::ChannelPolicy policy = pp::amp::ControlJsonChannelPolicy();
  policy.traffic = AmpTrafficClassOf(kLane);
  return policy;
}

pp::amp::ChannelPolicy AmpAccountCardTransport::InboundPolicy() {
  return amp::InboundReplyPolicy(OpenPolicy());
}

AmpAccountCardTransport::AmpAccountCardTransport(std::shared_ptr<PeerPort> port, WorkerPost post_worker)
    : impl_(std::make_shared<Impl>()), port_(std::move(port)) {
  impl_->post_worker = std::move(post_worker);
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
                             .post_worker = impl_->post_worker});
}

AmpAccountCardTransport::~AmpAccountCardTransport() {
  Stop();
}

void AmpAccountCardTransport::Start() {
  if (started_ || !port_) {
    return;
  }
  started_ = true;
  impl_->stopped.store(false, std::memory_order_release);
  (void)impl_->server->Attach(port_);
}

void AmpAccountCardTransport::Stop() {
  if (!started_) {
    return;
  }
  started_ = false;
  impl_->stopped.store(true, std::memory_order_release);
  impl_->server->Stop();
}

void AmpAccountCardTransport::SetAnswer(Answer answer) {
  std::lock_guard lock(impl_->answer_mutex);
  impl_->answer = std::move(answer);
}

void AmpAccountCardTransport::SetTargets(PeerTargets targets) {
  targets_ = std::move(targets);
}

void AmpAccountCardTransport::FetchAsync(const std::string& peer_id, const AccountCardRequest& request,
                                         std::function<void(Roe<AccountCardReply>)> on_done) {
  // A reply, a timeout or a failed open completes on the io lane: the caller's continuation goes to a worker, never
  // runs there. It verifies the card and writes the card store and contacts.json.
  auto finish = [on_done = std::move(on_done), post_worker = impl_->post_worker](Roe<AccountCardReply> value) {
    if (!on_done) {
      return;
    }
    auto deliver = [on_done, value = std::make_shared<Roe<AccountCardReply>>(std::move(value))]() mutable {
      on_done(std::move(*value));
    };
    post_worker ? post_worker(std::move(deliver)) : deliver();
  };
  if (!started_) {
    finish(Error("account card service not started"));
    return;
  }
  PeerRpcRequest ask{.peer_id = peer_id,
                     .reach = targets_.ReachOf(peer_id, peer_id),
                     .frames = {Body(EncodeAccountCardRequest(request))},
                     .timeout = kFetchTimeout};
  std::weak_ptr<Impl> weak = impl_;
  AskPeer(port_, std::move(ask), [weak, finish](PeerRpcRoe answer) {
    auto impl = weak.lock();
    if (!impl || impl->stopped.load(std::memory_order_acquire)) {
      finish(Error("account card service stopped"));
      return;
    }
    if (!answer) {
      finish(Error("account card: " + answer.error().message));
      return;
    }
    finish(DecodeAccountCardReply(std::string(answer.value().begin(), answer.value().end())));
  });
}

} // namespace pp::delivery
